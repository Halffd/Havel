#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "core/Value.hpp"

namespace fs_time = std::filesystem;

namespace havel {

class Environment;
class IHostAPI;
class Interpreter;

using ModuleFn = std::function<void(Environment &)>;
using InterpreterModuleFn = std::function<void(Environment &, Interpreter *)>;
using HostModuleFn = std::function<void(Environment &, std::shared_ptr<IHostAPI>)>;

class ModuleLoader {
public:

    // --- Resolved module info ---
    struct ResolvedModule {
        enum Type {
            Cached,           // Already in module cache
            BytecodeCache,    // .hvc file in ~/.cache/havel
            StdlibSource,     // .hv file in stdlib/
            PackageSource,    // .hv file in ~/.havel/packages/
            UserSource,       // .hv file in user search paths
            NativeExtension, // .so file
            HostBuiltin      // Host module (registered via host_function_globals_)
        };
        Type type;
        std::string canonicalPath;  // Resolved absolute path (empty for Cached/HostBuiltin)
        std::string moduleName;     // Original module name
        // For BytecodeCache: canonical path of the source .hv (or empty if no source on disk)
        // VM.cpp uses this to re-verify hash to detect mods to source.
        std::string sourcePath;
    };

    // --- Native extension handle ---
    struct NativeHandle {
        void* dlHandle = nullptr;
        std::string name;
    };

    // Cached module entry: exports + globals snapshot for internal function calls
    struct CachedModule {
        core::Value exports;
        std::shared_ptr<std::unordered_map<std::string, core::Value>> globals_snapshot;
    };

    ModuleLoader() = default;
    ~ModuleLoader();

    // Non-copyable, movable
    ModuleLoader(const ModuleLoader&) = delete;
    ModuleLoader& operator=(const ModuleLoader&) = delete;
    ModuleLoader(ModuleLoader&&) = default;
    ModuleLoader& operator=(ModuleLoader&&) = default;

    // ========================================================================
    // Search path management
    // ========================================================================
  void addSearchPath(const std::string& path);
  void addModuleSoPath(const std::string& path);
  void addCacheDir(const std::string& path);
  void setStdlibPath(const std::string& path);
  const std::vector<std::string>& getSearchPaths() const { return searchPaths_; }
  const std::vector<std::string>& getModuleSoPaths() const { return moduleSoPaths_; }
  const std::vector<std::string>& getCacheDirs() const { return cacheDirs_; }
  const std::string& getStdlibPath() const { return stdlibPath_; }
  static std::string getDefaultCacheDir();

    // ========================================================================
    // Path resolution (priority-based)
    // ========================================================================
    std::optional<ResolvedModule> resolve(const std::string& modulePath,
                                           const std::string& scriptDir) const;

    // ========================================================================
    // Module cache (for VM to store/retrieve loaded module exports)
    // ========================================================================
    bool isCached(const std::string& key) const;
    bool getCached(const std::string& key, core::Value* outValue) const;
    bool getCachedGlobals(const std::string& key, std::shared_ptr<std::unordered_map<std::string, core::Value>>* outGlobals) const;
    void putCache(const std::string& key, core::Value value);
    void putCache(const std::string& key, core::Value value,
                  const std::string &sourcePath, const std::string &bytecodePath);
    void putCacheWithGlobals(const std::string& key, core::Value value, std::shared_ptr<std::unordered_map<std::string, core::Value>> globals);
    void putCacheWithGlobals(const std::string& key, core::Value value, std::shared_ptr<std::unordered_map<std::string, core::Value>> globals,
                             const std::string &sourcePath, const std::string &bytecodePath);
    void clearCache();
    void invalidate(const std::string& key);

    // Resolve a module path to its canonical form for consistent caching.
    // Returns empty string if the module cannot be resolved.
    std::string canonicalizePath(const std::string& modulePath, const std::string& scriptDir) const;

    // Compute canonical path for a module without using cache (for cache key generation).
    // Returns empty string if the module cannot be resolved. Results are
    // memoized per (scriptDir, modulePath) for the lifetime of this
    // loader; the mutators below must clear the memo because they change
    // what resolution returns.
    std::string computeCanonicalPathNoCache(const std::string& modulePath,
                                             const std::string& scriptDir) const;

    // The uncached resolution itself. Only computeCanonicalPathNoCache
    // should call this.
    std::string computeCanonicalPathUncached(const std::string& modulePath,
                                             const std::string& scriptDir) const;

    // Number of filesystem resolutions performed for
    // (scriptDir, modulePath) in this process. Used by regression tests
    // to prove the process-local resolution memo resolves once.
    std::uint64_t resolutionCount(const std::string& modulePath,
                                  const std::string& scriptDir) const;

    // Compute SHA-256 hash of a file (for persistent cache index)
    static std::string sha256FileHex(const std::string& path);

    // Number of file hashes performed for `path` in this process. Used by
    // regression tests to prove the process-local validation memo avoids
    // rehashing an unchanged file.
    static std::uint64_t sha256FileHashCount(const std::string& path);

    // Deterministic flat cache filename for a compiled source file:
    //   lang.<stem>.hvc / std.<stem>.hvc for bundled modules,
    //   <stem>.<8-hex-path-hash>.hvc for user modules (avoids collisions
    //   between same-stem files in different directories).
    // `canonicalSourcePath` must be an absolute canonical path.
    static std::string cacheFileNameForSource(const std::string& canonicalSourcePath);

    // Content-keyed flat cache filename for a compiled source file:
    //   <ns>.<rel>.<8-hex-content-hash>.hvc for bundled modules, so two
    //   checkouts whose content for the same module name differs get
    //   DISTINCT entries instead of fighting over one shared file.
    //   The four self-hosted-compiler modules (lang.emitter/pratt/lexer/
    //   scope) keep their canonical names - their .hvc files are the
    //   pipeline fingerprint's inputs and must stay single.
    //   User modules keep their path-hash name (their identity is the
    //   path, not the content).
    // `canonicalSourcePath` must be an absolute canonical path.
    static std::string cacheFileNameForContent(const std::string& canonicalSourcePath);

    std::string getCacheDir() const;
    std::vector<core::Value> cachedValues() const;

    // ========================================================================
    // Native extension loading (.so via dlopen)
    // ========================================================================
    std::optional<NativeHandle> loadNativeExtension(const std::string& path);
    void unloadNativeExtensions();

    // ========================================================================
    // Backward compatibility: Environment-based host module registry
    // (deprecated - kept for HostModules.hpp/cpp which still reference it)
    // ========================================================================
    void add(const std::string& name, ModuleFn fn);
    void addInterpreter(const std::string& name, InterpreterModuleFn fn);
    void addHost(const std::string& name, HostModuleFn fn);
    bool load(Environment& env, const std::string& name,
               std::shared_ptr<IHostAPI> hostAPI = nullptr,
               Interpreter* interpreter = nullptr);
    bool has(const std::string& name) const;
    bool isLoaded(const std::string& name) const;
    std::vector<std::string> list() const;
    void clearLoaded();

private:
  // Search paths for .hv module resolution
  std::vector<std::string> searchPaths_;
  std::string stdlibPath_; // Bundled stdlib directory
  // Search paths for native module .so resolution (havel_mod_<name>.so)
  std::vector<std::string> moduleSoPaths_;
  // Additional cache directories for precompiled bytecode (e.g. /usr/share/havel/modules)
  std::vector<std::string> cacheDirs_;

  // Module cache: canonicalKey -> CachedModule (exports + globals snapshot)
  mutable std::unordered_map<std::string, CachedModule> cache_;

  // Per-cached-key freshness hints so a cache hit can still detect that the
  // underlying .hv source (or .hvc file) was modified and self-invalidate
  // without going all the way to a fresh resolve().
  //   key  = same as `cache_` key (canonical path or module name)
  //   src  = canonical path of the source .hv (empty if cache had no source)
  //   hvc  = canonical path of the .hvc (empty if cached from source)
  //   mtime_ns = nanoseconds since epoch of the most recently inspected file.
  struct CacheFreshness {
      std::string src;
      std::string hvc;
      long long mtime_ns = 0;
  };
  mutable std::unordered_map<std::string, CacheFreshness> freshness_;

  // Persistent bytecode cache index: module name -> source hash (SHA-256 hex)
  // Allows quick hash validation without loading .hvc file
  mutable std::unordered_map<std::string, std::string> bytecode_hash_index_;
  mutable std::string bytecode_hash_index_path_;
  mutable bool hash_index_loaded_ = false;

public:
  void updateHashIndex(const std::string& moduleName, const std::string& hash);

private:
  void loadHashIndex() const;
  void saveHashIndex() const;

  // True iff the source/.hvc on disk matches the recorded freshness hint.
  // If false, the entry must be invalidated before returning Cached.
  bool isFreshLocked(const std::string &key) const;
  static long long mtimeNs(const std::string &path);

  // Resolution cache to avoid repeated filesystem stats
  // Key: module path, Value: empty string = not found, non-empty = resolved canonical path
  // Cleared by addSearchPath / addCacheDir / setStdlibPath, which change
  // what resolution returns.
  mutable std::unordered_map<std::string, std::string> resolution_cache_;

  // Number of real (uncached) resolutions per memo key. Test-only
  // instrumentation: proves the memo above avoids rescanning.
  mutable std::unordered_map<std::string, std::uint64_t> resolution_count_;

  // Native extension handles (for dlopen/dlclose)
  std::unordered_map<std::string, NativeHandle> nativeHandles_;

  // Backward compat: Environment-based module registry (deprecated)
  std::unordered_map<std::string, ModuleFn> envModules_;
  std::unordered_map<std::string, HostModuleFn> hostFns_;
  std::unordered_map<std::string, InterpreterModuleFn> interpreterFns_;
  std::unordered_map<std::string, bool> hostModuleFlags_;
  std::unordered_map<std::string, bool> interpreterModuleFlags_;
  std::unordered_set<std::string> envLoaded_;
};

} // namespace havel