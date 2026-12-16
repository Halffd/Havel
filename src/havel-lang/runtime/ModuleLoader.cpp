#include "ModuleLoader.hpp"
#include "c/ModulePlugin.h"
#include "dl/Loader.h"
#include "../compiler/runtime/RuntimeSupport.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <system_error>
#include <array>
#include <fstream>
#include <span>
#include <unordered_map>

#ifndef _WIN32
#include <dlfcn.h>
#include <sys/stat.h>
#else
#include <windows.h>
#endif

// SHA-256 implementation (local copy for ModuleLoader to avoid circular deps)
namespace {
const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = (block[i*4] << 24) | (block[i*4+1] << 16) | (block[i*4+2] << 8) | block[i*4+3];
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ((w[i-15] >> 7) | (w[i-15] << 25)) ^ ((w[i-15] >> 18) | (w[i-15] << 14)) ^ (w[i-15] >> 3);
        uint32_t s1 = ((w[i-2] >> 17) | (w[i-2] << 15)) ^ ((w[i-2] >> 19) | (w[i-2] << 13)) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    for (int i = 0; i < 64; ++i) {
        uint32_t s1 = ((e >> 6) | (e << 26)) ^ ((e >> 11) | (e << 21)) ^ ((e >> 25) | (e << 7));
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + s1 + ch + SHA256_K[i] + w[i];
        uint32_t s0 = ((a >> 2) | (a << 30)) ^ ((a >> 13) | (a << 19)) ^ ((a >> 22) | (a << 10));
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = s0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len) {
    uint32_t state[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };
    size_t pos = 0;
    while (len >= 64) {
        sha256_transform(state, data + pos);
        pos += 64;
        len -= 64;
    }
    uint8_t block[64] = {0};
    memcpy(block, data + pos, len);
    block[len] = 0x80;
    size_t bit_len = (pos + len) * 8;
    if (len >= 56) {
        sha256_transform(state, block);
        memset(block, 0, 64);
    }
    block[63] = bit_len & 0xFF;
    block[62] = (bit_len >> 8) & 0xFF;
    block[61] = (bit_len >> 16) & 0xFF;
    block[60] = (bit_len >> 24) & 0xFF;
    block[59] = (bit_len >> 32) & 0xFF;
    block[58] = (bit_len >> 40) & 0xFF;
    block[57] = (bit_len >> 48) & 0xFF;
    block[56] = (bit_len >> 56) & 0xFF;
    sha256_transform(state, block);
    std::array<uint8_t, 32> out;
    for (int i = 0; i < 8; ++i) {
        out[i*4] = state[i] >> 24;
        out[i*4+1] = state[i] >> 16;
        out[i*4+2] = state[i] >> 8;
        out[i*4+3] = state[i];
    }
    return out;
}

std::array<uint8_t, 32> sha256_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::vector<uint8_t> buf((std::istreambuf_iterator<char>(f)), {});
    return sha256(buf.data(), buf.size());
}

std::string sha256_file_hex_uncached(const std::string& path) {
    auto hash = sha256_file(path);
    std::ostringstream oss;
    for (uint8_t b : hash) oss << std::hex << std::setw(2) << std::setfill('0') << (int)b;
    return oss.str();
}

// A file version observed by the process. The inode identity distinguishes
// replacement from in-place modification; size and both timestamps catch
// ordinary rewrites. Nanosecond fields are used where the platform exposes
// them.
struct FileFingerprint {
    bool present = false;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t size = 0;
    std::int64_t mtime_seconds = 0;
    std::int64_t mtime_nanoseconds = 0;
    std::int64_t ctime_seconds = 0;
    std::int64_t ctime_nanoseconds = 0;

    bool operator==(const FileFingerprint&) const = default;
};

FileFingerprint fileFingerprint(const std::string& path) {
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::exists(status)) {
        return {};
    }

    FileFingerprint fingerprint;
    fingerprint.present = true;
    const auto fileSize = std::filesystem::file_size(path, ec);
    if (ec) {
        fingerprint.present = false;
        return fingerprint;
    }
    fingerprint.size = fileSize;

#ifndef _WIN32
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        fingerprint.present = false;
        return fingerprint;
    }
    fingerprint.device = static_cast<std::uint64_t>(st.st_dev);
    fingerprint.inode = static_cast<std::uint64_t>(st.st_ino);
#if defined(__APPLE__)
    fingerprint.mtime_seconds = static_cast<std::int64_t>(st.st_mtimespec.tv_sec);
    fingerprint.mtime_nanoseconds = static_cast<std::int64_t>(st.st_mtimespec.tv_nsec);
    fingerprint.ctime_seconds = static_cast<std::int64_t>(st.st_ctimespec.tv_sec);
    fingerprint.ctime_nanoseconds = static_cast<std::int64_t>(st.st_ctimespec.tv_nsec);
#else
    fingerprint.mtime_seconds = static_cast<std::int64_t>(st.st_mtim.tv_sec);
    fingerprint.mtime_nanoseconds = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
    fingerprint.ctime_seconds = static_cast<std::int64_t>(st.st_ctim.tv_sec);
    fingerprint.ctime_nanoseconds = static_cast<std::int64_t>(st.st_ctim.tv_nsec);
#endif
#else
    // Windows has no stable inode number in the CRT stat structure. The
    // file index from the handle plus its timestamps provides the same
    // replacement/modification boundary for this process-local memo.
    HANDLE handle = CreateFileA(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        fingerprint.present = false;
        return fingerprint;
    }
    BY_HANDLE_FILE_INFORMATION info {};
    const bool ok = GetFileInformationByHandle(handle, &info) != FALSE;
    CloseHandle(handle);
    if (!ok) {
        fingerprint.present = false;
        return fingerprint;
    }
    fingerprint.device = static_cast<std::uint64_t>(info.dwVolumeSerialNumber);
    fingerprint.inode = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) |
                        static_cast<std::uint64_t>(info.nFileIndexLow);
    ULARGE_INTEGER time {};
    time.LowPart = info.ftLastWriteTime.dwLowDateTime;
    time.HighPart = info.ftLastWriteTime.dwHighDateTime;
    fingerprint.mtime_seconds = static_cast<std::int64_t>(time.QuadPart / 10'000'000ULL);
    fingerprint.mtime_nanoseconds =
        static_cast<std::int64_t>((time.QuadPart % 10'000'000ULL) * 100ULL);
    ULARGE_INTEGER changeTime {};
    changeTime.LowPart = info.ftCreationTime.dwLowDateTime;
    changeTime.HighPart = info.ftCreationTime.dwHighDateTime;
    fingerprint.ctime_seconds = static_cast<std::int64_t>(changeTime.QuadPart / 10'000'000ULL);
    fingerprint.ctime_nanoseconds =
        static_cast<std::int64_t>((changeTime.QuadPart % 10'000'000ULL) * 100ULL);
#endif
    return fingerprint;
}

struct FileHashMemoEntry {
    FileFingerprint fingerprint;
    std::string hash;
    std::uint64_t hash_count = 0;
    bool hashed = false;
    std::mutex mutex;
};

// One SHA-256 result per observed file version. The table is process-local
// and thread-safe. Valid and invalid results are both memoized: the hash is
// the value, so an unreadable file's empty result is cached exactly like a
// successful hash.
class FileHashMemo {
public:
    static FileHashMemo& instance() {
        static FileHashMemo memo;
        return memo;
    }

    std::string hash(const std::string& path) {
        const std::string canonical = canonicalPath(path);
        const auto fingerprint = fileFingerprint(canonical);

        std::shared_ptr<FileHashMemoEntry> entry;
        {
            std::lock_guard lock(mutex_);
            auto it = entries_.find(canonical);
            if (it == entries_.end()) {
                entry = std::make_shared<FileHashMemoEntry>();
                entries_.emplace(canonical, entry);
            } else {
                entry = it->second;
            }
        }

        // Serialize hashes for one path, but not for unrelated paths: a
        // large module must not block lookups of other modules.
        std::lock_guard entryLock(entry->mutex);
        if (entry->hashed && entry->fingerprint == fingerprint) {
            return entry->hash;
        }
        std::string hash = sha256_file_hex_uncached(canonical);
        entry->fingerprint = fingerprint;
        entry->hash = std::move(hash);
        entry->hashed = true;
        ++entry->hash_count;
        return entry->hash;
    }

    std::uint64_t hashCount(const std::string& path) {
        const std::string canonical = canonicalPath(path);
        std::shared_ptr<FileHashMemoEntry> entry;
        {
            std::lock_guard lock(mutex_);
            auto it = entries_.find(canonical);
            if (it == entries_.end()) return 0;
            entry = it->second;
        }
        std::lock_guard entryLock(entry->mutex);
        return entry->hash_count;
    }

private:
    static std::string canonicalPath(const std::string& path) {
        std::error_code ec;
        auto canonical = std::filesystem::canonical(path, ec);
        if (!ec) return canonical.string();
        return path;
    }

    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<FileHashMemoEntry>> entries_;
};

std::string sha256_file_hex(const std::string& path) {
    return FileHashMemo::instance().hash(path);
}

std::string sha256_hex(const std::string& data) {
    auto hash = sha256(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    std::ostringstream oss;
    for (uint8_t b : hash) oss << std::hex << std::setw(2) << std::setfill('0') << (int)b;
    return oss.str();
}

} // anonymous namespace

namespace havel {

namespace {
// Split a canonical source path into the bundled-module namespace
// ("lang"/"std"/"app") and the path relative to that namespace root
// ("math/math" for lang/math/math.hv). Returns false for a source that is
// not a bundled module.
bool splitBundledModulePath(const std::string& canonicalSourcePath,
                            std::string& nsOut,
                            std::string& relOut) {
    std::string normalized = canonicalSourcePath;
    for (char& c : normalized) {
        if (c == '\\') c = '/';
    }
    for (const char* ns : {"lang", "std", "app"}) {
        std::string marker = std::string("/modules/") + ns + "/";
        auto pos = normalized.find(marker);
        if (pos != std::string::npos) {
            // relative path without extension, slashes -> dots:
            // math/math.hv -> math.math ; math.hv -> math
            std::string rel = normalized.substr(pos + marker.size());
            if (rel.size() > 3 && rel.substr(rel.size() - 3) == ".hv")
                rel = rel.substr(0, rel.size() - 3);
            for (char& c : rel) {
                if (c == '/') c = '.';
            }
            nsOut = ns;
            relOut = rel;
            return true;
        }
    }
    return false;
}
} // anonymous namespace

namespace {
// Map a bytecode-cache key ("lang.<stem>", "std.<stem>", "app.<stem>",
// a content-keyed "<ns>.<stem>.<8hex>", or a user flat-cache
// "stem.<8hex>") back to a live source file with the same stem on the
// module search path. Returns "" when no live candidate exists
// (installed bundles / AOT-only deployments).
std::string findLiveSourceForCacheName(
    const std::string& hashKey,
    const std::vector<std::string>& searchPaths) {
    namespace fs = std::filesystem;
    std::string stem;
    for (const char* prefix : {"lang.", "std.", "app."}) {
      if (hashKey.starts_with(prefix)) {
        stem = hashKey.substr(std::strlen(prefix));
        break;
      }
    }
    if (stem.empty()) {
      // User flat-cache name: stem.<8 hex chars>
      auto dot = hashKey.rfind('.');
      if (dot != std::string::npos && hashKey.size() - dot == 9) {
        stem = hashKey.substr(0, dot);
      } else {
        stem = hashKey;
      }
    } else {
      // Content-keyed bundled-module name: strip the trailing
      // "<8 hex chars>" content hash so the stem resolves to the live
      // source again ("lang.debug.a1b2c3d4" -> "debug").
      auto dot = stem.rfind('.');
      if (dot != std::string::npos && stem.size() - dot == 9) {
        bool allHex = true;
        for (size_t i = dot + 1; i < stem.size(); ++i) {
          char c = stem[i];
          if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            allHex = false;
            break;
          }
        }
        if (allHex) {
          stem = stem.substr(0, dot);
        }
      }
    }
    // Nested bundled-module cache names carry the subpath with slashes
    // encoded as dots (lang.math.math <- lang/math/math.hv). Resolve from
    // the deepest candidate: try the full dotted form as a nested path
    // first, then fall back to treating the last segment as the stem.
    // Otherwise "lang.math.math" looked up stem "math" and matched the
    // top-level lang/math.hv wrapper instead of lang/math/math.hv.
    std::vector<fs::path> candidates;
    {
      std::string nested = stem;
      size_t lastDot = nested.rfind('.');
      if (lastDot != std::string::npos) {
        std::string dir = nested.substr(0, lastDot);
        std::string leaf = nested.substr(lastDot + 1);
        for (char& c : dir) {
          if (c == '.') c = '/';
        }
        candidates.push_back(fs::path(dir) / (leaf + ".hv"));
      }
    }
    candidates.push_back(fs::path(stem + ".hv"));
    for (const auto& sp : searchPaths) {
      for (const auto& rel : candidates) {
        fs::path cand = fs::path(sp) / rel;
        if (fs::exists(cand)) {
          try { return fs::canonical(cand).string(); }
          catch (...) { return cand.string(); }
        }
      }
    }
    return "";
}
} // anonymous namespace

std::string ModuleLoader::cacheFileNameForSource(const std::string& canonicalSourcePath) {
    namespace fs = std::filesystem;

    // Bundled-module cache names keep the namespace prefix and encode the
    // path RELATIVE to the namespace root so a nested module
    // (lang/math/math.hv) cannot collide with a top-level one
    // (lang/math.hv): both used to compress to "lang.math", the flat
    // cache held one bytecode for two different sources, and importing
    // the nested one served the wrapper's .hvc - whose own `use
    // "math/math"` then tripped the circular-dependency guard and
    // dropped every sidecar export (math.randint returned null).
    std::string ns;
    std::string rel;
    if (splitBundledModulePath(canonicalSourcePath, ns, rel)) {
        return ns + "." + rel;
    }

    // User module: stem + short hash of the canonical path so two files with
    // the same stem in different directories cannot clobber each other.
    std::string normalized = canonicalSourcePath;
    for (char& c : normalized) {
        if (c == '\\') c = '/';
    }
    std::string stem = fs::path(normalized).stem().string();
    std::string hash = sha256_hex(normalized);
    return stem + "." + hash.substr(0, 8);
}

std::string ModuleLoader::cacheFileNameForContent(const std::string& canonicalSourcePath) {
    namespace fs = std::filesystem;

    // Content-keyed cache name for a BUNDLED module:
    //   <ns>.<rel>.<8-hex-content-hash>
    //
    // ~/.cache/havel is one flat namespace shared by every checkout on the
    // box, and the bundled-module entries used to be keyed by NAME alone
    // (lang.debug.hvc). Two checkouts whose content for the same module
    // name differs therefore fought over ONE file: each launch rejected
    // the other's entry (the embedded source hash did not match the live
    // source), recompiled it and re-stamped it with its own identity, so
    // the next launch rejected that one again - a permanent ping-pong that
    // rewrote the entry on every launch and cost a full recompile each
    // time. Keying by CONTENT gives diverged checkouts distinct files
    // and leaves identical content sharing one entry.
    //
    // The four self-hosted-compiler modules (lang.emitter/pratt/lexer/scope)
    // keep their canonical names: their .hvc files ARE the pipeline
    // fingerprint's inputs, so their entries must stay single and
    // resolvable by name. The set lives in one place
    // (RuntimeSupport.cpp's kFingerprintInputs); ask it, do not restate it.
    std::string ns;
    std::string rel;
    if (splitBundledModulePath(canonicalSourcePath, ns, rel)) {
        if (havel::compiler::isPipelineFingerprintInput(ns + "." + rel + ".hvc")) {
            return ns + "." + rel;
        }
        std::string contentHash = sha256_file_hex(canonicalSourcePath);
        if (!contentHash.empty()) {
            return ns + "." + rel + "." + contentHash.substr(0, 8);
        }
        // Unreadable source: fall back to the name-only key. The loader
        // validates the embedded hash against the live source before
        // serving, so a name-only entry can never be served for
        // mismatched content.
        return ns + "." + rel;
    }

    // User modules already carry a path hash in their key; the source
    // path - not the content - is their identity, and a user module is
    // not shared across checkouts under one name.
    return cacheFileNameForSource(canonicalSourcePath);
}

ModuleLoader::~ModuleLoader() {
    unloadNativeExtensions();
}

// Build a BytecodeCache ResolvedModule. If the .hv source next to .hvc exists
// (or was located), record its canonical path so the VM can re-verify the
// embedded source hash against the live file content.
static ModuleLoader::ResolvedModule makeBcCache(const std::filesystem::path &hvcPath,
                                                const std::filesystem::path &hvPath,
                                                const std::string &modulePath) {
    namespace fs = std::filesystem;
    std::string bcPath;
    try { bcPath = fs::canonical(hvcPath).string(); }
    catch (...) { bcPath = hvcPath.string(); }
    std::string srcPath;
    if (fs::exists(hvPath)) {
        try { srcPath = fs::canonical(hvPath).string(); }
        catch (...) { srcPath = hvPath.string(); }
    }
    return ModuleLoader::ResolvedModule{ModuleLoader::ResolvedModule::BytecodeCache,
                                        bcPath, modulePath, srcPath};
}

void ModuleLoader::addSearchPath(const std::string& path) {
    searchPaths_.push_back(path);
    // A new search path changes what bare module names resolve to, so
    // every memoized resolution is potentially wrong now.
    resolution_cache_.clear();
    resolution_count_.clear();
}

void ModuleLoader::addModuleSoPath(const std::string& path) {
  moduleSoPaths_.push_back(path);
}

void ModuleLoader::addCacheDir(const std::string& path) {
  cacheDirs_.push_back(path);
  // A new cache dir can hold entries that previously did not resolve.
  resolution_cache_.clear();
  resolution_count_.clear();
}

void ModuleLoader::setStdlibPath(const std::string& path) {
    stdlibPath_ = path;
    // Bundled modules are found relative to the stdlib root.
    resolution_cache_.clear();
    resolution_count_.clear();
}

std::uint64_t ModuleLoader::resolutionCount(const std::string& modulePath,
                                            const std::string& scriptDir) const {
  std::string k = scriptDir;
  k.push_back('\0');
  k.append(modulePath);
  auto it = resolution_count_.find(k);
  return it == resolution_count_.end() ? 0U : it->second;
}

// Compute canonical path for a module without using cache (for cache key generation)
  std::string ModuleLoader::computeCanonicalPathNoCache(const std::string& modulePath,
                                                         const std::string& scriptDir) const {
    // Memoize the resolution. The result depends on modulePath, scriptDir
    // AND the current search paths / cache dirs / stdlib path, so any
    // mutation of those must clear the memo (see addSearchPath,
    // addCacheDir, setStdlibPath). The empty string is a legitimate memo
    // value: a module that does not resolve must not re-scan the search
    // paths on every lookup. Process-local, per loader instance - no
    // cross-process persistence and no mtime checks, because the memo
    // lives only as long as one script run.
    std::string memoKey = scriptDir;
    memoKey.push_back('\0');
    memoKey.append(modulePath);
    auto it = resolution_cache_.find(memoKey);
    if (it != resolution_cache_.end()) {
      return it->second;
    }
    const std::string resolved = computeCanonicalPathUncached(modulePath, scriptDir);
    resolution_cache_.emplace(std::move(memoKey), resolved);
    return resolved;
  }

  std::string ModuleLoader::computeCanonicalPathUncached(const std::string& modulePath,
                                                          const std::string& scriptDir) const {
    namespace fs = std::filesystem;
    std::string name = modulePath;

    // Instrumentation for regression tests: count real (uncached)
    // resolutions per memo key. A memoized lookup does not reach here,
    // so the count proves the memo avoids filesystem work.
    {
      std::string k = scriptDir;
      k.push_back('\0');
      k.append(modulePath);
      ++resolution_count_[std::move(k)];
    }

    // Check if path is absolute
    if (fs::path(modulePath).is_absolute()) {
      if (fs::exists(modulePath)) {
        try {
          return fs::canonical(modulePath).string();
        } catch (...) {
          return "";
        }
      }
      return "";
    }

    // Handle explicit relative paths starting with ./ or ../
    if (modulePath.starts_with("./") || modulePath.starts_with("../")) {
      fs::path resolved = fs::path(scriptDir) / modulePath;
      if (fs::exists(resolved)) {
        try {
          return fs::canonical(resolved).string();
        } catch (...) {
          return "";
        }
      }
      return "";
    }

    // For bare module names, try priority search (same logic as resolve but without cache)
    std::string cacheDir = getCacheDir();
    std::string canonicalPath;

    // 1. lang.<name>.hvc (lang modules take priority)
    // Bundled-module cache entries are content-keyed
    // ("lang.<name>.<8hex>.hv"), so the exact name-only file no longer
    // exists; match the "<ns>.<name>" prefix and take the newest match.
    //
    // "Newest" is only a tie-breaker for the installed-bundle case (no
    // live source). When a live source IS known, the entry for THIS
    // tree's content is the only correct one: several checkouts can have
    // entries for the same module name, and picking another checkout's
    // copy would make this process identify the module by a foreign
    // path. So resolve the live source first and ask for its exact
    // content-keyed entry.
    auto findCachedHv = [&](const std::string& stemPrefix) -> std::string {
      // The entry that belongs to THIS tree's content, if any.
      std::string liveSource =
          findLiveSourceForCacheName(stemPrefix, searchPaths_);
      std::string ownEntry;
      if (!liveSource.empty() && fs::exists(liveSource)) {
        ownEntry = cacheFileNameForContent(liveSource);
        fs::path ownHv = fs::path(cacheDir) / (ownEntry + ".hv");
        if (fs::exists(ownHv)) {
          try { return fs::canonical(ownHv).string(); }
          catch (...) { return ownHv.string(); }
        }
      }
      std::error_code dirEc;
      std::vector<fs::path> matches;
      for (const auto& entry : fs::directory_iterator(cacheDir, dirEc)) {
        if (dirEc) break;
        const std::string fname = entry.path().filename().string();
        if (!fname.ends_with(".hv")) continue;
        const std::string stem = fname.substr(0, fname.size() - 3);
        // Either the plain name ("lang.debug") or the content-keyed name
        // ("lang.debug.a1b2c3d4"). A longer stem must differ from the
        // prefix only by a content hash, so "lang.debugger" does not
        // match the "lang.debug" prefix.
        if (stem == stemPrefix) {
          matches.push_back(entry.path());
        } else if (stem.size() > stemPrefix.size() + 1 &&
                   stem.starts_with(stemPrefix) &&
                   stem[stemPrefix.size()] == '.') {
          const std::string suffix =
              stem.substr(stemPrefix.size() + 1);
          if (suffix.size() == 8) {
            bool allHex = true;
            for (char c : suffix) {
              if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                allHex = false;
                break;
              }
            }
            if (allHex) matches.push_back(entry.path());
          }
        }
      }
      if (matches.empty()) return "";
      auto newest = std::max_element(
          matches.begin(), matches.end(),
          [](const fs::path& a, const fs::path& b) {
            return fs::last_write_time(a) < fs::last_write_time(b);
          });
      try { return fs::canonical(*newest).string(); }
      catch (...) { return newest->string(); }
    };

    if (auto p = findCachedHv("lang." + name); !p.empty()) {
      return p;
    }

    // 2. std.<name>.hvc (stdlib modules)
    if (auto p = findCachedHv("std." + name); !p.empty()) {
      return p;
    }

    // 3. Check script directory for local .hv modules
    if (!scriptDir.empty()) {
      fs::path scriptDirPath(scriptDir);
      fs::path hvPath = scriptDirPath / (name + ".hv");
      if (fs::exists(hvPath)) {
        try {
          return fs::canonical(hvPath).string();
        } catch (...) {}
      }
      // Package-style: scriptDir/name/name.hv
      fs::path pkgDir = scriptDirPath / name;
      fs::path pkgHvPath = pkgDir / (name + ".hv");
      if (fs::exists(pkgHvPath)) {
        try {
          return fs::canonical(pkgHvPath).string();
        } catch (...) {}
      }
    }

    // 4. Check stdlibPath_ for name.hv
    if (!stdlibPath_.empty()) {
      fs::path stdlibHv = fs::path(stdlibPath_) / (name + ".hv");
      if (fs::exists(stdlibHv)) {
        try {
          return fs::canonical(stdlibHv).string();
        } catch (...) {}
      }
    }

    // 5. Check search paths for .hv files
    for (const auto& sp : searchPaths_) {
      fs::path spDir(sp);
      fs::path hvPath = spDir / (name + ".hv");
      if (fs::exists(hvPath)) {
        try {
          return fs::canonical(hvPath).string();
        } catch (...) {}
      }
    }

    // 6. Check for native plugins (.so files): the search paths, then the
    // script's own directory (Havel++ modules build a .so next to the
    // script that uses them).
    if (!scriptDir.empty()) {
      fs::path soPath = fs::path(scriptDir) / (name + ".so");
      if (fs::exists(soPath)) {
        try {
          return fs::canonical(soPath).string();
        } catch (...) {}
      }
    }
    for (const auto& sp : searchPaths_) {
      fs::path spDir(sp);
      fs::path soPath = spDir / (name + ".so");
      if (fs::exists(soPath)) {
        try {
          return fs::canonical(soPath).string();
        } catch (...) {}
      }
      fs::path libPath = spDir / ("libhavel_" + name + ".so");
      if (fs::exists(libPath)) {
        try {
          return fs::canonical(libPath).string();
        } catch (...) {}
      }
      fs::path pluginPath = spDir / ("havel_mod_" + name + ".so");
      if (fs::exists(pluginPath)) {
        try {
          return fs::canonical(pluginPath).string();
        } catch (...) {}
      }
    }

    return "";
  }

  std::optional<ModuleLoader::ResolvedModule>
  ModuleLoader::resolve(const std::string& modulePath,
                        const std::string& scriptDir) const {
  namespace fs = std::filesystem;

  std::string name = modulePath;

  // 1b. Check cache directory first (compiled .hvc bytecode)
  // Load hash index for persistent cache validation
  loadHashIndex();
  std::string cacheDir = getCacheDir();

  auto checkBcCache = [&](const fs::path& hvcPath, const fs::path& hvPath,
                          const std::string& hashKey) -> std::optional<ResolvedModule> {
    if (!fs::exists(hvcPath)) return std::nullopt;

    // Prefer validating against the LIVE source embedded in the .hvc
    // header (serializeChunk embeds the canonical path + sha256 of the
    // tree it was compiled from). The cache-copy .hv next to the .hvc
    // is refreshed only when a compile actually happens, so editing
    // modules/lang/<name>.hv leaves the copy - and the hash index that
    // hashes it - matching the OLD content forever: bare-name loads
    // (use scope, use lexer) kept serving pre-edit bytecode with no
    // signal (observed live: appended probe global invisible after
    // edit + run). When the embedded path exists, hash it directly.
    {
      // Header-prefix read only: this lambda runs on every bare-name
      // module resolution and .hvc files can be megabytes, so never load
      // the whole file just to validate the source identity.
      auto srcInfo = havel::compiler::ValueSerializer::peekSourceInfoFile(
          hvcPath.string());
      // Pipeline gate: stamped (v5) entries record the identity of the
      // self-hosted compiler (emitter/pratt bytecode caches) that produced
      // them. Source-hash validation alone cannot see pipeline changes:
      // an emitter fix produces different bytecode from identical source,
      // and the stale entry kept serving (observed live with smoke-test
      // entries after emitter/pratt fixes). Reject BEFORE any serve path
      // below when the current compiler identity differs. Unstamped
      // entries (v4, or missing fingerprint inputs) keep legacy behavior
      // and heal to stamped on the next compile.
      //
      // The gate is skipped for the fingerprint-input modules themselves
      // (lang.emitter/pratt/lexer/scope): the fingerprint is the hash of
      // those very .hvc files, so any recompile of one changes the
      // fingerprint and would mark the others stale, which rewrites their
      // .hvc files too - an endless rebuild cycle costing a full
      // recompilation every run. Their staleness is already covered by
      // the embedded source-hash check below.
      if (srcInfo.hasInfo && !srcInfo.pipelineFingerprint.empty() &&
          !havel::compiler::isPipelineFingerprintInput(hashKey)) {
        const std::string currentFp =
            havel::compiler::computePipelineFingerprint(cacheDir);
        if (!currentFp.empty() &&
            currentFp != srcInfo.pipelineFingerprint) {
          return std::nullopt;  // stale pipeline: recompile from source
        }
      }
      if (srcInfo.hasInfo) {
        // The flat cache is global but source trees are not: a parallel
        // worktree's binary may have compiled this entry against ITS
        // copy of the module, and the recorded path says nothing about
        // THIS tree's sources. Bytecode depends only on source CONTENT,
        // so validate by hashing the live source this loader would use
        // (via the search paths) and comparing size+sha256 with the
        // embedded identity. Identical content across trees reuses;
        // diverged content falls through to recompile.
        std::string liveCandidate =
            findLiveSourceForCacheName(hashKey, searchPaths_);
        if (!liveCandidate.empty() && fs::exists(liveCandidate)) {
          std::error_code sizeEc;
          const auto liveSize =
              fs::file_size(liveCandidate, sizeEc);
          std::string liveHash = sha256_file_hex(liveCandidate);
          static const char hexDigits[] = "0123456789abcdef";
          std::string embeddedHex;
          embeddedHex.reserve(srcInfo.hash.size() * 2);
          for (uint8_t b : srcInfo.hash) {
            embeddedHex += hexDigits[b >> 4];
            embeddedHex += hexDigits[b & 0x0F];
          }
          if (!liveHash.empty() && liveHash == embeddedHex &&
              !sizeEc && liveSize == srcInfo.size) {
            return makeBcCache(hvcPath, hvPath, modulePath);
          }
          if (!liveHash.empty() && liveHash != embeddedHex) {
            // Live source changed since this .hvc was compiled -
            // stale, do not serve it.
            ::havel::debug("[BC-CACHE] stale: hash mismatch {} (live {} != embedded {})",
                           hashKey, liveHash.substr(0, 8), embeddedHex.substr(0, 8));
            return std::nullopt;
          }
          // Size differs but hash matches: identity must hold on BOTH
          // fields - treat as stale.
          if (!liveHash.empty() && liveHash == embeddedHex &&
              !sizeEc && liveSize != srcInfo.size) {
            ::havel::debug("[BC-CACHE] stale: size mismatch {} (live {} != embedded {})",
                           hashKey, liveSize, srcInfo.size);
            return std::nullopt;
          }
        }
        // No live candidate (installed bundles) or unresolved identity:
        // fall through to the legacy validations below.
      }
    }

    // Check persistent hash index first (cache-copy based; legacy path
    // for hvcs without embedded source info)
    loadHashIndex();
    auto hashIt = bytecode_hash_index_.find(hashKey);
    if (hashIt != bytecode_hash_index_.end() && fs::exists(hvPath)) {
      // Compute current source hash
      std::string currentHash = sha256_file_hex(hvPath.string());
      if (currentHash == hashIt->second) {
        // Index matches the cache COPY. The copy only refreshes when a
        // compile actually happens, so a live source edit is invisible
        // to it. When the copy mirrors a live source file that exists
        // on the search path, require that match too; otherwise
        // (installed bundles with no live source) the copy match is
        // the best available validation.
        std::string liveCandidate =
            findLiveSourceForCacheName(hashKey, searchPaths_);
        if (!liveCandidate.empty()) {
          std::string liveHash = sha256_file_hex(liveCandidate);
          if (!liveHash.empty() && liveHash != currentHash) {
            // Live source drifted from the copy - stale, fall through.
            return std::nullopt;
          }
        }
        return makeBcCache(hvcPath, hvPath, modulePath);
      }
      // Hash mismatch - cache is stale, fall through to mtime check
    }

    // Fallback to mtime check. The hvc's mtime is NOT trustworthy for
    // hash-less caches: GLBS rewrites bump it on every cold load
    // without recompiling, and emit_pipeline copies the source beside
    // the cache after the build step, so both mtimes can be newer than
    // the bytecode inside. When a live source for this cache name
    // exists on the search path, serve only if the hvc is at least as
    // new as the LIVE source (dev flow); installed bundles without live
    // sources keep the cache-copy comparison.
    std::string liveCandidate =
        findLiveSourceForCacheName(hashKey, searchPaths_);
    if (!liveCandidate.empty()) {
      auto hvcTime = fs::last_write_time(hvcPath);
      bool liveNewer = false;
      std::error_code liveEc;
      auto liveTime = fs::last_write_time(liveCandidate, liveEc);
      if (!liveEc && liveTime > hvcTime) liveNewer = true;
      if (liveNewer) return std::nullopt;
      return makeBcCache(hvcPath, hvPath, modulePath);
    }
    auto hvcTime = fs::last_write_time(hvcPath);
    bool newerOrEqual = !fs::exists(hvPath) ||
                        hvcTime >= fs::last_write_time(hvPath);
    if (newerOrEqual) return makeBcCache(hvcPath, hvPath, modulePath);
    return std::nullopt;
  };

  // Check the flat cache for a resolved source file. The cache filename is
  // derived from the canonical source path - for a bundled module it also
  // carries a hash of the source CONTENT, so same-stem files in different
  // directories cannot collide AND two checkouts with diverged content for
  // the same module name get distinct entries.
  auto flatCacheFor = [&](const std::string& canonicalSrcPath,
                          ResolvedModule::Type srcType)
      -> std::optional<ResolvedModule> {
    std::string cacheName = cacheFileNameForContent(canonicalSrcPath);
    // Validate the bytecode cache (hash + mtime) against the LIVE source
    // file, not the cached .hv copy. Otherwise editing the source after the
    // cache is written never invalidates it, and stale/mismatched bytecode is
    // reused (observed as "Failed to load bytecode").
    auto bc = checkBcCache(fs::path(cacheDir) / (cacheName + ".hvc"),
                           canonicalSrcPath,
                           cacheName);
    if (bc) return bc;
    return ResolvedModule{srcType, canonicalSrcPath, modulePath, ""};
  };

  // Check if path is absolute. Bytecode caches live only in ~/.cache/havel;
  // there is no side-by-side .hvc next to source files.
  if (fs::path(modulePath).is_absolute()) {
    if (fs::exists(modulePath)) {
      try {
        return flatCacheFor(fs::canonical(modulePath).string(),
                            ResolvedModule::UserSource);
      } catch (...) {
        return ResolvedModule{ResolvedModule::UserSource, modulePath, modulePath, ""};
      }
    }
    return std::nullopt;
  }

  // Handle explicit relative paths starting with ./ or ../
  if (modulePath.starts_with("./") || modulePath.starts_with("../")) {
    fs::path resolved = fs::path(scriptDir) / modulePath;
    if (fs::exists(resolved)) {
      return flatCacheFor(fs::canonical(resolved).string(),
                          ResolvedModule::UserSource);
    }
    return std::nullopt;
  }

// For bare module names, try priority search

  // Compute canonical path for cache key (consistent with loadModule's canonicalizePath)
  std::string canonicalKey = computeCanonicalPathNoCache(modulePath, scriptDir);

  // 1. Check cache (already loaded?) using canonical path as key
  // If already in cache, return Cached type - BUT first drop the entry if the
  // underlying source filename has been touched since we cached it.
  if (!canonicalKey.empty() && cache_.count(canonicalKey) > 0) {
    if (!isFreshLocked(canonicalKey)) {
      cache_.erase(canonicalKey);
      freshness_.erase(canonicalKey);
    } else {
      return ResolvedModule{ResolvedModule::Cached, "", canonicalKey, ""};
    }
  }

  // 1. lang.<name>.hvc (lang modules take priority)
  // The bundled-module cache entries are CONTENT-keyed (see
  // cacheFileNameForContent): the entry for a module is found by
  // hashing the live source this loader would use and looking the
  // content-keyed name up. Two checkouts whose content for the same
  // module name differs therefore get distinct entries instead of
  // overwriting one shared file on every launch.
  auto checkBundledCache = [&](const std::string& ns,
                               const std::string& name) -> std::optional<ResolvedModule> {
    const std::string bareKey = ns + "." + name;
    // Resolve the live source for this namespace/name, then derive the
    // content-keyed cache name from it.
    std::string liveSource = findLiveSourceForCacheName(bareKey, searchPaths_);
    std::string cacheKey = bareKey;
    if (!liveSource.empty() && fs::exists(liveSource)) {
      cacheKey = cacheFileNameForContent(liveSource);
    }
    if (auto bc = checkBcCache(
          fs::path(cacheDir) / (cacheKey + ".hvc"),
          fs::path(cacheDir) / (cacheKey + ".hv"),
          cacheKey)) {
      return bc;
    }
    return std::nullopt;
  };

  if (auto bc = checkBundledCache("lang", name)) {
    return *bc;
  }

  // 2. std.<name>.hvc (stdlib modules)
  if (auto bc = checkBundledCache("std", name)) {
    return *bc;
  }

  // 3. app.<name>.hvc (app modules)
  if (auto bc = checkBundledCache("app", name)) {
    return *bc;
  }

  // 2. Check script directory for local .hv modules. The flat cache is
  // consulted for each resolved source; there is no scriptDir/name.hvc.
  if (!scriptDir.empty()) {
    fs::path scriptDirPath(scriptDir);

    auto pickHv = [&](const fs::path& basePath) -> std::optional<ResolvedModule> {
      fs::path hvPath = fs::path(basePath) / (name + ".hv");
      if (fs::exists(hvPath)) {
        return flatCacheFor(fs::canonical(hvPath).string(),
                            ResolvedModule::UserSource);
      }
      return std::nullopt;
    };

    auto local = pickHv(scriptDirPath);
    if (local) return local;

    // Package-style: scriptDir/name/name.hv
    fs::path pkgDir = scriptDirPath / name;
    auto pkg = pickHv(pkgDir);
    if (pkg) return pkg;
  }

  // 3. Check stdlibPath_ for name.hv
  // But first, check if there's a plugin (native extension) for this module
  // in the search paths, to allow plugins to override stdlib .hv files.
  // The script's own directory comes first: Havel++ modules build a .so
  // next to the script that uses them.
  if (!scriptDir.empty()) {
    fs::path soPath = fs::path(scriptDir) / (name + ".so");
    if (fs::exists(soPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
                            fs::canonical(soPath).string(), modulePath, ""};
    }
  }
  for (const auto& sp : searchPaths_) {
    fs::path spDir(sp);
    fs::path soPath = spDir / (name + ".so");
    if (fs::exists(soPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
                            fs::canonical(soPath).string(), modulePath, ""};
    }
    fs::path libPath = spDir / ("libhavel_" + name + ".so");
    if (fs::exists(libPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
                            fs::canonical(libPath).string(), modulePath, ""};
    }
    // Also check plugin naming convention (havel_mod_<name>.so)
    fs::path pluginPath = fs::path(sp) / ("havel_mod_" + name + ".so");
    if (fs::exists(pluginPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
                            fs::canonical(pluginPath).string(), modulePath, ""};
    }
  }

  // 4. Check stdlibPath_ for name.hv. Bytecode caches live only in
  // ~/.cache/havel, never side-by-side in the stdlib directory.
  if (!stdlibPath_.empty()) {
    // First check directly in stdlibPath_ (backwards compatibility)
    fs::path stdlibHvPath = fs::path(stdlibPath_) / (name + ".hv");
    if (fs::exists(stdlibHvPath)) {
      // Check if there's a plugin for this module before using the .hv file
      fs::path stdlibPluginPath = fs::path(stdlibPath_) / (name + havel_loader_suffix());
      if (fs::exists(stdlibPluginPath)) {
        return ResolvedModule{ResolvedModule::NativeExtension,
                              fs::canonical(stdlibPluginPath).string(), modulePath, ""};
      }
      // Also check search paths for plugins
      for (const auto& sp : searchPaths_) {
        fs::path spDir(sp);
        fs::path soPath = spDir / (name + ".so");
        if (fs::exists(soPath)) {
          return ResolvedModule{ResolvedModule::NativeExtension,
                                fs::canonical(soPath).string(), modulePath, ""};
        }
        fs::path libPath = spDir / ("libhavel_" + name + ".so");
        if (fs::exists(libPath)) {
          return ResolvedModule{ResolvedModule::NativeExtension,
                                fs::canonical(libPath).string(), modulePath, ""};
        }
        fs::path pluginPath = fs::path(sp) / ("havel_mod_" + name + ".so");
        if (fs::exists(pluginPath)) {
          return ResolvedModule{ResolvedModule::NativeExtension,
                                fs::canonical(pluginPath).string(), modulePath, ""};
        }
      }
      return flatCacheFor(fs::canonical(stdlibHvPath).string(),
                          ResolvedModule::StdlibSource);
    }
    // Search subdirectories of stdlibPath_ (e.g., stdlibPath_/std/name.hv, stdlibPath_/type/name.hv)
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(stdlibPath_, ec)) {
      if (ec) break;
      if (!entry.is_directory()) continue;
      fs::path subdirHvPath = entry.path() / (name + ".hv");
      if (fs::exists(subdirHvPath)) {
        // Check for plugin in subdirectory
        fs::path subdirPluginPath = entry.path() / (name + havel_loader_suffix());
        if (fs::exists(subdirPluginPath)) {
          return ResolvedModule{ResolvedModule::NativeExtension,
                                fs::canonical(subdirPluginPath).string(), modulePath, ""};
        }
        // Also check search paths for plugins
        for (const auto& sp : searchPaths_) {
          fs::path spDir(sp);
          fs::path soPath = spDir / (name + ".so");
          if (fs::exists(soPath)) {
            return ResolvedModule{ResolvedModule::NativeExtension,
                                  fs::canonical(soPath).string(), modulePath, ""};
          }
          fs::path libPath = spDir / ("libhavel_" + name + ".so");
          if (fs::exists(libPath)) {
            return ResolvedModule{ResolvedModule::NativeExtension,
                                  fs::canonical(libPath).string(), modulePath, ""};
          }
          fs::path pluginPath = fs::path(sp) / ("havel_mod_" + name + ".so");
          if (fs::exists(pluginPath)) {
            return ResolvedModule{ResolvedModule::NativeExtension,
                                  fs::canonical(pluginPath).string(), modulePath, ""};
          }
        }
        return flatCacheFor(fs::canonical(subdirHvPath).string(),
                            ResolvedModule::StdlibSource);
      }
    }
  }

  // 5. Check ~/.havel/packages/name/name.hv. Bytecode caches live only in
  // ~/.cache/havel, never inside the package directory.
  if (const char* home = std::getenv("HOME")) {
    fs::path pkgDir = fs::path(home) / ".havel" / "packages" / name;
    fs::path pkgHvPath = pkgDir / (name + ".hv");
    if (fs::exists(pkgHvPath)) {
      return flatCacheFor(fs::canonical(pkgHvPath).string(),
                          ResolvedModule::PackageSource);
    }
  }

// 6. Check each user search path for name.hv or name/name.hv
  for (const auto& sp : searchPaths_) {
      fs::path spDir(sp);

      fs::path hvPath = spDir / (name + ".hv");
      if (fs::exists(hvPath)) {
        return flatCacheFor(fs::canonical(hvPath).string(),
                            ResolvedModule::UserSource);
      }

      // Try name/name.hv (package style)
      fs::path pkgDir = spDir / name;
      fs::path hvPkgPath = pkgDir / (name + ".hv");
      if (fs::exists(hvPkgPath)) {
        return flatCacheFor(fs::canonical(hvPkgPath).string(),
                            ResolvedModule::UserSource);
      }
  }

  // 7. Check each search path for native extensions (.so)
  for (const auto& sp : searchPaths_) {
    fs::path spDir(sp);

    // Try name.so
    fs::path soPath = spDir / (name + ".so");
    if (fs::exists(soPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
        fs::canonical(soPath).string(), modulePath, ""};
    }

    // Try libhavel_name.so
    fs::path libPath = spDir / ("libhavel_" + name + ".so");
    if (fs::exists(libPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
        fs::canonical(libPath).string(), modulePath, ""};
    }
  }

  // 7b. Check module .so paths for havel_mod_<name>.so (plugin naming convention)
  for (const auto& sp : moduleSoPaths_) {
    fs::path soPath = fs::path(sp) / ("havel_mod_" + name + ".so");
    if (fs::exists(soPath)) {
      return ResolvedModule{ResolvedModule::NativeExtension,
        fs::canonical(soPath).string(), modulePath, ""};
    }
  }

    // 8. Check for host builtin module
    if (hostFns_.count(name) > 0 || envModules_.count(name) > 0) {
        return ResolvedModule{ResolvedModule::HostBuiltin, "", modulePath, ""};
    }

    return std::nullopt;
}

bool ModuleLoader::isCached(const std::string& key) const {
    return cache_.count(key) > 0;
}

bool ModuleLoader::getCached(const std::string& key, core::Value* outValue) const {
    auto it = cache_.find(key);
    if (it == cache_.end()) {
        return false;
    }
    if (outValue) {
        *outValue = it->second.exports;
    }
    return true;
}

bool ModuleLoader::getCachedGlobals(const std::string& key, std::shared_ptr<std::unordered_map<std::string, core::Value>>* outGlobals) const {
    auto it = cache_.find(key);
    if (it == cache_.end()) {
        return false;
    }
    if (outGlobals) {
        *outGlobals = it->second.globals_snapshot;
    }
    return true;
}

void ModuleLoader::putCache(const std::string& key, core::Value value) {
    cache_[key] = CachedModule{value, nullptr};
}

void ModuleLoader::putCache(const std::string& key, core::Value value,
                            const std::string &sourcePath, const std::string &bytecodePath) {
    cache_[key] = CachedModule{value, nullptr};
    freshness_[key] = CacheFreshness{sourcePath, bytecodePath,
                                     std::max(mtimeNs(sourcePath), mtimeNs(bytecodePath))};
}

void ModuleLoader::putCacheWithGlobals(const std::string& key, core::Value value, std::shared_ptr<std::unordered_map<std::string, core::Value>> globals) {
    cache_[key] = CachedModule{value, globals};
}

void ModuleLoader::putCacheWithGlobals(const std::string& key, core::Value value, std::shared_ptr<std::unordered_map<std::string, core::Value>> globals,
                                       const std::string &sourcePath, const std::string &bytecodePath) {
    cache_[key] = CachedModule{value, globals};
    freshness_[key] = CacheFreshness{sourcePath, bytecodePath,
                                     std::max(mtimeNs(sourcePath), mtimeNs(bytecodePath))};
}

void ModuleLoader::clearCache() {
    cache_.clear();
    freshness_.clear();
}

void ModuleLoader::invalidate(const std::string& key) {
    cache_.erase(key);
    freshness_.erase(key);
}

long long ModuleLoader::mtimeNs(const std::string &path) {
    if (path.empty()) return 0;
    namespace fs = std::filesystem;
    std::error_code ec;
    auto t = fs::last_write_time(path, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        t.time_since_epoch()).count();
}

bool ModuleLoader::isFreshLocked(const std::string &key) const {
    auto it = freshness_.find(key);
    if (it == freshness_.end()) return true; // no hint, treat as fresh
    const auto &h = it->second;
    // Compare the most-recently-touched side. If both source and .hvc were
    // recorded, just check the newer of the two (which is what we'd inspect
    // during resolve); in practice we check both and bail if either changed.
    if (!h.src.empty()) {
        long long m = mtimeNs(h.src);
        if (m != h.mtime_ns && !h.hvc.empty()) return false;
        // For source-only entries (no .hvc), expect mtime to match.
        if (h.hvc.empty() && m != h.mtime_ns) return false;
    }
    if (!h.hvc.empty()) {
        long long m = mtimeNs(h.hvc);
        if (m != h.mtime_ns) return false;
    }
    return true;
  }

  void ModuleLoader::loadHashIndex() const {
    if (hash_index_loaded_) return;
    hash_index_loaded_ = true;

    std::string cacheDir = getCacheDir();
    bytecode_hash_index_path_ = (std::filesystem::path(cacheDir) / ".havel_bytecode_hash_index").string();

    std::ifstream file(bytecode_hash_index_path_);
    if (!file.is_open()) return;

    std::string line;
    while (std::getline(file, line)) {
      if (line.empty() || line[0] == '#') continue;
      size_t pos = line.find(' ');
      if (pos != std::string::npos) {
        std::string module = line.substr(0, pos);
        std::string hash = line.substr(pos + 1);
        bytecode_hash_index_[module] = hash;
      }
    }
  }

  void ModuleLoader::saveHashIndex() const {
    if (bytecode_hash_index_path_.empty()) return;

    std::ofstream file(bytecode_hash_index_path_);
    if (!file.is_open()) return;

    for (const auto& [module, hash] : bytecode_hash_index_) {
      file << module << ' ' << hash << '\n';
    }
  }

  void ModuleLoader::updateHashIndex(const std::string& moduleName, const std::string& hash) {
    loadHashIndex();
    bytecode_hash_index_[moduleName] = hash;
    saveHashIndex();
  }

  std::string ModuleLoader::sha256FileHex(const std::string& path) {
    return sha256_file_hex(path);
  }

  std::uint64_t ModuleLoader::sha256FileHashCount(const std::string& path) {
    return ::FileHashMemo::instance().hashCount(path);
  }

  std::string ModuleLoader::canonicalizePath(const std::string& modulePath,
                                             const std::string& scriptDir) const {
    // Identity function for the module cache key: MUST return the same
    // canonical source path for every spelling of one file, whether or
    // not the module is already loaded. resolve() could not be used
    // here: on a cache hit it returns ResolvedModule{Cached, "", key, ""}
    // with an EMPTY canonicalPath, so canonicalizePath returned "" and
    // loadModule fell back to the RAW import string as key - importing
    // the same file under two spellings ("modglob/x" from a driver vs
    // "x" from a sibling module) then loaded TWO module instances with
    // separate sidecars: module state split-brain (verified: direct
    // call bumped one instance, the sibling's call bumped the other).
    // computeCanonicalPathNoCache resolves against the source tree and
    // the cached-bytecode names without consulting the in-memory
    // module cache, so the key is stable across spellings and load
    // order.
    return computeCanonicalPathNoCache(modulePath, scriptDir);
  }

  std::string ModuleLoader::getCacheDir() const {
    // Check additional cache directories first (system precompiled bytecode)
    for (const auto& dir : cacheDirs_) {
        std::error_code ec;
        if (std::filesystem::exists(dir, ec) && !ec) {
            return dir;
        }
    }
    // Fall back to user cache directory
    return getDefaultCacheDir();
  }

  std::string ModuleLoader::getDefaultCacheDir() {
    // Same XDG_CACHE_HOME semantics as havel::Env::cache(): both writers
    // (autoCacheBytecodeChunk, HavelLauncher) and readers (module
    // resolution) must agree on ONE location, and tests need to be able
    // to point the whole binary at a scratch cache via XDG_CACHE_HOME.
    // This used to hardcode $HOME/.cache, silently ignoring the override
    // and forcing test runs onto the shared cache.
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) {
      return (std::filesystem::path(xdg) / "havel").string();
    }
    const char* home = std::getenv("HOME");
    if (!home) home = "/tmp";
    return (std::filesystem::path(home) / ".cache" / "havel").string();
  }

  std::vector<core::Value> ModuleLoader::cachedValues() const {
    std::vector<core::Value> values;
    values.reserve(cache_.size());
    for (const auto& [key, val] : cache_) {
        values.push_back(val.exports);
    }
    return values;
}

std::optional<ModuleLoader::NativeHandle>
ModuleLoader::loadNativeExtension(const std::string& path) {
  auto it = nativeHandles_.find(path);
  if (it != nativeHandles_.end()) {
    return it->second;
  }

#ifndef _WIN32
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    std::cerr << "dlopen failed: " << dlerror() << std::endl;
    return std::nullopt;
  }

  using InfoFn = const HavelModuleABI *(*)(void);
  InfoFn info_fn = reinterpret_cast<InfoFn>(dlsym(handle, "havel_module_info"));
  if (info_fn) {
    const HavelModuleABI *abi = info_fn();
    // Build identity: reject plugins compiled against different ABI
    // headers - their inlined host-VM code corrupts memory at runtime
    // (SIGFPE in hash modulo observed from a stale plugin).
    static const char *host_id =
        HAVEL_MODULE_BUILD_ID_STR(HAVEL_MODULE_BUILD_ID);
    const char *plugin_id = abi ? abi->build_id : nullptr;
    if (abi && (!plugin_id || strcmp(plugin_id, host_id) != 0)) {
      std::cerr << "ModuleLoader: build id mismatch for " << path
                << " (plugin " << (plugin_id ? plugin_id : "(none)")
                << ", host " << host_id
                << ") - stale plugin, rebuild it" << std::endl;
      dlclose(handle);
      return std::nullopt;
    }
    if (abi && abi->abi_version >= 1 &&
        abi->abi_version <= HAVEL_MODULE_ABI_VERSION && abi->register_fn) {
      // register_fn must be called with VMApi* from the VM
      // For now just store the handle; the VM will call register_fn
    }
  }
#else
  HMODULE handle = LoadLibraryA(path.c_str());
  if (!handle) {
    std::cerr << "LoadLibrary failed: " << GetLastError() << std::endl;
    return std::nullopt;
  }
#endif

  NativeHandle nh;
  nh.dlHandle = static_cast<void*>(handle);
  nh.name = path;
  nativeHandles_[path] = nh;

      return nh;
}

void ModuleLoader::unloadNativeExtensions() {
    for (auto& [name, handle] : nativeHandles_) {
        if (handle.dlHandle) {
#ifndef _WIN32
            dlclose(handle.dlHandle);
#else
            FreeLibrary(static_cast<HMODULE>(handle.dlHandle));
#endif
}
  }

  nativeHandles_.clear();
}

// ============================================================================
// Backward compatibility: Environment-based host module registry
// ============================================================================

void ModuleLoader::add(const std::string& name, ModuleFn fn) {
    envModules_[name] = fn;
    hostModuleFlags_[name] = false;
    interpreterModuleFlags_[name] = false;
}

void ModuleLoader::addInterpreter(const std::string& name, InterpreterModuleFn fn) {
    interpreterFns_[name] = fn;
    hostModuleFlags_[name] = false;
    interpreterModuleFlags_[name] = true;
}

void ModuleLoader::addHost(const std::string& name, HostModuleFn fn) {
    envModules_[name] = [](Environment &env) {
        // Placeholder - will fail at load time if hostAPI not provided
    };
    hostFns_[name] = fn;
    hostModuleFlags_[name] = true;
    interpreterModuleFlags_[name] = false;
}

bool ModuleLoader::load(Environment& env, const std::string& name,
                     std::shared_ptr<IHostAPI> hostAPI,
                     Interpreter* interpreter) {
    // Check if interpreter module
    if (interpreterModuleFlags_[name]) {
        auto it = interpreterFns_.find(name);
        if (it != interpreterFns_.end()) {
            it->second(env, interpreter);
            envLoaded_.insert(name);
            return true;
        }
        return false;
    }

    // Check if host module
    if (hostModuleFlags_[name]) {
        if (!hostAPI) {
            throw std::runtime_error("Host module '" + name + "' requires host API");
        }
        auto hostIt = hostFns_.find(name);
        if (hostIt != hostFns_.end()) {
            hostIt->second(env, hostAPI);
            envLoaded_.insert(name);
            return true;
        }
        return false;
    }

    // Standard module
    auto it = envModules_.find(name);
    if (it == envModules_.end()) {
        return false;
    }

    it->second(env);
    envLoaded_.insert(name);
    return true;
}

bool ModuleLoader::has(const std::string& name) const {
    return envModules_.count(name) > 0 || hostFns_.count(name) > 0 ||
           interpreterFns_.count(name) > 0;
}

bool ModuleLoader::isLoaded(const std::string& name) const {
    return envLoaded_.count(name) > 0;
}

std::vector<std::string> ModuleLoader::list() const {
    std::vector<std::string> names;
    for (const auto& [name, fn] : envModules_) {
        names.push_back(name);
    }
    return names;
}

void ModuleLoader::clearLoaded() {
    envLoaded_.clear();
}

} // namespace havel
