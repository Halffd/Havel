/*
 * FsModule.cpp - File system stdlib for VM (VMApi)
 * Pure VM implementation using VMApi
 */
#include "FsModule.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <mutex>
#include <set>

#ifndef _WIN32
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>
#include <cstdlib>
#include <dirent.h>
#include <fnmatch.h>
#include <glob.h>
#endif

#include "havel-lang/core/Value.hpp"

using havel::compiler::Value;
using havel::compiler::VMApi;

namespace fs = std::filesystem;

namespace havel::stdlib {

static Value createFileObject(const fs::path &path, const VMApi &api) {
  auto obj = api.makeObject();

  api.setField(obj, "name", api.makeString(path.filename().string()));
  api.setField(obj, "path", api.makeString(path.string()));

  std::string ext = path.extension().string();
  if (!ext.empty() && ext[0] == '.') 
    ext = ext.substr(1);
  api.setField(obj, "extension", api.makeString(ext));

    std::error_code ec;
    auto fsize = fs::file_size(path, ec);
  api.setField(obj, "size",
      Value::makeInt(ec ? 0 : static_cast<int64_t>(fsize)));

  auto lwt = fs::last_write_time(path, ec);
  if (!ec) {
    auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
      std::chrono::file_clock::to_sys(lwt));
    api.setField(obj, "modified",
        Value::makeInt(static_cast<int64_t>(sctp.time_since_epoch().count())));
  } else {
    api.setField(obj, "modified", Value::makeInt(0));
  }

#ifndef _WIN32
  struct stat st;
  if (::stat(path.c_str(), &st) == 0) {
    api.setField(obj, "access",
        Value::makeInt(static_cast<int64_t>(st.st_atime)));
    api.setField(obj, "birthDate",
        Value::makeInt(static_cast<int64_t>(st.st_ctime)));
    api.setField(obj, "permissions",
        Value::makeInt(static_cast<int64_t>(st.st_mode & 07777)));
  } else {
    api.setField(obj, "access", Value::makeInt(0));
    api.setField(obj, "birthDate", Value::makeInt(0));
    api.setField(obj, "permissions", Value::makeInt(0));
  }
#endif

  auto isDir = fs::is_directory(path, ec);
  api.setField(obj, "isDir", Value::makeBool(isDir));
  api.setField(obj, "isFile", Value::makeBool(!isDir));
  api.setField(obj, "isSymlink",
      Value::makeBool(fs::is_symlink(path, ec)));

  return obj;
}

static Value createStatObject(const fs::path &path, const VMApi &api) {
  auto obj = api.makeObject();

#ifndef _WIN32
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) {
    if (::lstat(path.c_str(), &st) != 0) {
      return Value::makeNull();
    }
  }

  api.setField(obj, "dev", Value::makeInt(static_cast<int64_t>(st.st_dev)));
  api.setField(obj, "ino", Value::makeInt(static_cast<int64_t>(st.st_ino)));
  api.setField(obj, "mode", Value::makeInt(static_cast<int64_t>(st.st_mode)));
  api.setField(obj, "nlink", Value::makeInt(static_cast<int64_t>(st.st_nlink)));
  api.setField(obj, "uid", Value::makeInt(static_cast<int64_t>(st.st_uid)));
  api.setField(obj, "gid", Value::makeInt(static_cast<int64_t>(st.st_gid)));
  api.setField(obj, "size", Value::makeInt(static_cast<int64_t>(st.st_size)));
  api.setField(obj, "atime", Value::makeInt(static_cast<int64_t>(st.st_atime)));
  api.setField(obj, "mtime", Value::makeInt(static_cast<int64_t>(st.st_mtime)));
  api.setField(obj, "ctime", Value::makeInt(static_cast<int64_t>(st.st_ctime)));

  api.setField(obj, "isFile",
      Value::makeBool(S_ISREG(st.st_mode)));
  api.setField(obj, "isDir",
      Value::makeBool(S_ISDIR(st.st_mode)));
  api.setField(obj, "isSymlink",
      Value::makeBool(S_ISLNK(st.st_mode)));
  api.setField(obj, "isCharDevice",
      Value::makeBool(S_ISCHR(st.st_mode)));
  api.setField(obj, "isBlockDevice",
      Value::makeBool(S_ISBLK(st.st_mode)));
  api.setField(obj, "isFifo",
      Value::makeBool(S_ISFIFO(st.st_mode)));
  api.setField(obj, "isSocket",
      Value::makeBool(S_ISSOCK(st.st_mode)));
  api.setField(obj, "permissions",
      Value::makeInt(static_cast<int64_t>(st.st_mode & 07777)));

  std::error_code ec;
  auto lwt = fs::last_write_time(path, ec);
  if (!ec) {
    auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
      std::chrono::file_clock::to_sys(lwt));
    api.setField(obj, "birthDate",
        Value::makeInt(static_cast<int64_t>(sctp.time_since_epoch().count())));
  } else {
    api.setField(obj, "birthDate", Value::makeInt(static_cast<int64_t>(st.st_ctime)));
  }
#endif

  return obj;
}

static void walkDir(const fs::path &dir, std::vector<fs::path> &results, const VMApi &api) {
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        results.push_back(entry.path());
        if (entry.is_directory()) {
            walkDir(entry.path(), results, api);
        }
    }
}

static bool globMatch(const std::string &pattern, const std::string &name) {
#ifndef _WIN32
    return fnmatch(pattern.c_str(), name.c_str(), FNM_PATHNAME | FNM_PERIOD) == 0;
#else
    (void)pattern; (void)name;
    return false;
#endif
}

// Split an absolute glob pattern into base directory + pattern so the walker
// (which matches entries relative to `dir`) can serve "/var/log/*.log".
// No-op for relative patterns or when the caller passed an explicit dir.
static void splitAbsoluteGlob(std::string &pattern, std::string &dir,
                              bool hasDirArg) {
    if (hasDirArg || pattern.empty() || pattern[0] != '/')
        return;
    size_t wild = pattern.find_first_of("*?[");
    size_t from = (wild == std::string::npos) ? pattern.size() - 1 : wild;
    size_t slash = pattern.rfind('/', from);
    if (slash != std::string::npos) {
        dir = (slash == 0) ? "/" : pattern.substr(0, slash);
        pattern = pattern.substr(slash + 1);
    }
}

static void globSearch(const fs::path &dir, const std::string &pattern,
                       bool recursive, std::vector<fs::path> &results) {
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(dir, ec)) {
        std::string name = entry.path().filename().string();
        if (globMatch(pattern, name)) {
            results.push_back(entry.path());
        }
        if (entry.is_directory() && recursive) {
            globSearch(entry.path(), pattern, recursive, results);
        }
    }
}

// POSIX glob() wrapper - the only place the OS pattern matcher is invoked.
// GLOB_TILDE expands ~; GLOB_BRACE (glibc/GNU) expands {a,b}; *, ?, [abc],
// [a-z] are standard. Matches are explicitly sorted (POSIX glob sorts
// unless GLOB_NOSORT, and scripts want deterministic order); no matches is
// an empty vector, never an error (GLOB_NOMATCH is the normal empty case).
static std::vector<std::string> posixGlobSorted(const std::string &pattern) {
    std::vector<std::string> matches;
#ifndef _WIN32
    glob_t result;
    int flags = GLOB_TILDE;
#ifdef GLOB_BRACE
    flags |= GLOB_BRACE;
#endif
    if (glob(pattern.c_str(), flags, nullptr, &result) == 0) {
        matches.reserve(result.gl_pathc);
        for (size_t i = 0; i < result.gl_pathc; ++i)
            matches.emplace_back(result.gl_pathv[i]);
        globfree(&result);
    }
#else
    (void)pattern;
#endif
    std::sort(matches.begin(), matches.end());
    return matches;
}

// Shared fs.glob body.
//  - one-arg, no `**`: the pattern names paths directly and goes through
//    POSIX glob().
//  - `**` patterns and the two-arg form: recursive filename walk. The
//    search root is `dir` (or, for one-arg `path/**/base`, the literal
//    path prefix before `**`); the base pattern is the remainder after
//    `**/`. A missing search root yields an empty result, not null.
// Always sorted; sorted order is what scripts iterate deterministically.
static std::vector<std::string> runGlob(const std::string &pattern, std::string dir,
                                        bool hasDir) {
    const bool recursive = pattern.find("**") != std::string::npos;
    if (!hasDir && !recursive) {
        return posixGlobSorted(pattern);
    }

    std::vector<std::string> out;
    std::string basePattern = pattern;
    if (recursive) {
        size_t pos = pattern.find("**/");
        if (pos != std::string::npos) {
            std::string prefix = pattern.substr(0, pos);
            while (!prefix.empty() && prefix.back() == '/')
                prefix.pop_back();
            if (!prefix.empty() && !hasDir)
                dir = prefix;
            basePattern = pattern.substr(pos + 3);
        }
        if (basePattern.empty())
            basePattern = "*";
    }
    if (dir.empty())
        dir = ".";
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
        return out;
    std::vector<fs::path> results;
    globSearch(dir, basePattern, recursive, results);
    out.reserve(results.size());
    for (const auto &p : results)
        out.push_back(p.string());
    std::sort(out.begin(), out.end());
    return out;
}

static bool globPathIsDir(const std::string &p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

struct FileHandle {
    int fd;
    std::string path;
    std::string mode;
    off_t pos;
    bool open;
};

struct LockEntry {
    int fd;
    LockEntry() : fd(-1) {}
    explicit LockEntry(int f) : fd(f) {}
};

static std::set<FileHandle *> &getFileHandles() {
    static std::set<FileHandle *> handles;
    return handles;
}

static FileHandle *getHandle(const Value &v, const VMApi &api) {
  if (!v.isObjectId()) return nullptr;
  if (!api.hasField(v, "__handle_ptr")) return nullptr;
  auto ptrVal = api.getField(v, "__handle_ptr");
  if (!ptrVal.isInt()) return nullptr;
  return reinterpret_cast<FileHandle *>(static_cast<intptr_t>(ptrVal.asInt()));
}

static std::unordered_map<std::string, LockEntry> &getLockedFiles() {
    static std::unordered_map<std::string, LockEntry> locked;
    return locked;
}

static std::mutex &getFileLockMutex() {
    static std::mutex mtx;
    return mtx;
}

void registerFsModule(const VMApi &api) {

    // fs.exists
    api.registerFunction(
        "fs.exists", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            return Value::makeBool(fs::exists(path));
        });

    // fs.writable
    api.registerFunction(
        "fs.writable", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            return Value::makeBool(access(path.c_str(), W_OK) == 0);
        });

    // fs.isDir
    api.registerFunction(
        "fs.isDir", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::is_directory(path, ec));
        });

    // fs.isFile
    api.registerFunction(
        "fs.isFile", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::is_regular_file(path, ec));
        });

    // fs.isSymlink
    api.registerFunction(
        "fs.isSymlink", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::is_symlink(path, ec));
        });

    // fs.size
    api.registerFunction(
        "fs.size", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeInt(-1);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            auto sz = fs::file_size(path, ec);
            if (ec)
                return Value::makeInt(-1);
            return Value::makeInt(static_cast<int64_t>(sz));
        });

    // fs.read
    api.registerFunction(
"fs.read", [api](const std::vector<Value> &args) {
        if (args.empty())
            return Value::makeNull();
        std::string path = api.resolveString(args[0]);
        std::ifstream file(path);
        if (!file.is_open())
            return Value::makeNull();
        std::stringstream ss;
        ss << file.rdbuf();
        std::string content = ss.str();
        return api.makeString(content);
    });

    // fs.readDir
    api.registerFunction(
        "fs.readDir", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
  auto arr = api.makeArray();
  for (const auto &entry : fs::directory_iterator(path, ec)) {
    auto fileObj = createFileObject(entry.path(), api);
    api.push(arr, fileObj);
  }
  return arr;
});

    // fs.readLines
    api.registerFunction(
        "fs.readLines", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::ifstream file(path);
            if (!file.is_open())
                return Value::makeNull();
  auto arr = api.makeArray();
  std::string line;
  while (std::getline(file, line)) {
    api.push(arr, api.makeString(line));
  }
  return arr;
});

    // fs.write
    api.registerFunction(
        "fs.write", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::string content = api.resolveString(args[1]);
            std::ofstream file(path);
            if (!file.is_open())
                return Value::makeBool(false);
            file << content;
            return Value::makeBool(true);
        });

    // fs.append
    api.registerFunction(
        "fs.append", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::string content = api.resolveString(args[1]);
            std::ofstream file(path, std::ios::app);
            if (!file.is_open())
                return Value::makeBool(false);
            file << content;
            return Value::makeBool(true);
        });

    // fs.touch
    api.registerFunction(
        "fs.touch", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::ofstream file(path, std::ios::app);
            if (!file.is_open())
                return Value::makeNull();
            return createFileObject(path, api);
        });

    // fs.mkdir
    api.registerFunction(
        "fs.mkdir", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::create_directory(path, ec));
        });

    // fs.mkdirAll
    api.registerFunction(
        "fs.mkdirAll", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            fs::create_directories(path, ec);
            return Value::makeBool(!ec);
        });

    // fs.delete (legacy name)
    api.registerFunction(
        "fs.delete", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::remove(path, ec));
        });

    // fs.rm (same as delete, more conventional)
    api.registerFunction(
        "fs.rm", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::remove(path, ec));
        });

    // fs.remove - the std::filesystem spelling of fs.rm. Scripts reach for
    // this name (it was the natural choice in 10 in-repo smoke tests), and
    // until the namespace guard landed, calling it silently resolved to
    // null: the call looked like it worked and the file was never removed.
    api.registerFunction(
        "fs.remove", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            return Value::makeBool(fs::remove(path, ec));
        });

    // fs.remove_all - recursive removal of a directory tree, the
    // std::filesystem spelling of fs.rmdir(path, true).
    api.registerFunction(
        "fs.remove_all", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            fs::remove_all(path, ec);
            return Value::makeBool(!ec);
        });

    // fs.copy
    api.registerFunction(
        "fs.copy", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string src = api.resolveString(args[0]);
            std::string dst = api.resolveString(args[1]);
            std::error_code ec;
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            return Value::makeBool(!ec);
        });

    // fs.copyDir (recursive directory copy)
    api.registerFunction(
        "fs.copyDir", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string src = api.resolveString(args[0]);
            std::string dst = api.resolveString(args[1]);
            std::error_code ec;
            fs::copy(src, dst, fs::copy_options::recursive, ec);
            return Value::makeBool(!ec);
        });

    // fs.move
    api.registerFunction(
        "fs.move", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string src = api.resolveString(args[0]);
            std::string dst = api.resolveString(args[1]);
            std::error_code ec;
            fs::rename(src, dst, ec);
            return Value::makeBool(!ec);
        });

    // fs.rename (same as move, explicit name)
    api.registerFunction(
        "fs.rename", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string src = api.resolveString(args[0]);
            std::string dst = api.resolveString(args[1]);
            std::error_code ec;
            fs::rename(src, dst, ec);
            return Value::makeBool(!ec);
        });

    // fs.rmdir (directory removal, recursive if second arg is true)
    api.registerFunction(
        "fs.rmdir", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            bool recursive = args.size() > 1 && api.toBool(args[1]);
            if (recursive) {
                fs::remove_all(path, ec);
                return Value::makeBool(!ec);
            }
            return Value::makeBool(fs::remove(path, ec));
        });

    // fs.stat (detailed file metadata)
    api.registerFunction(
        "fs.stat", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            return createStatObject(path, api);
        });

    // fs.symlink (create symbolic link)
    api.registerFunction(
        "fs.symlink", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string target = api.resolveString(args[0]);
            std::string link = api.resolveString(args[1]);
            std::error_code ec;
            fs::create_symlink(target, link, ec);
            return Value::makeBool(!ec);
        });

    // fs.readlink (read symbolic link target)
    api.registerFunction(
        "fs.readlink", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            auto target = fs::read_symlink(path, ec);
            if (ec)
                return Value::makeNull();
            return api.makeString(target.string());
        });

    // fs.chmod
    api.registerFunction(
        "fs.chmod", [api](const std::vector<Value> &args) {
            if (args.size() < 2)
                return Value::makeBool(false);
            std::string path = api.resolveString(args[0]);
            int mode = 0644;
            if (args[1].isInt()) {
                mode = static_cast<int>(args[1].asInt());
            } else if (args[1].isDouble()) {
                mode = static_cast<int>(args[1].asDouble());
            }
#ifndef _WIN32
            int ret = ::chmod(path.c_str(), static_cast<mode_t>(mode));
            return Value::makeBool(ret == 0);
#else
            (void)path; (void)mode;
            return Value::makeBool(false);
#endif
        });

    // fs.walk (recursive directory walk, returns flat array of paths)
    api.registerFunction(
        "fs.walk", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::error_code ec;
            if (!fs::is_directory(path, ec))
                return Value::makeNull();
  std::vector<fs::path> results;
  walkDir(path, results, api);
  auto arr = api.makeArray();
  for (const auto &p : results) {
    api.push(arr, api.makeString(p.string()));
  }
  return arr;
});

// fs.traverse (same as walk but returns FileObjects instead of strings)
  api.registerFunction(
  "fs.traverse", [api](const std::vector<Value> &args) {
  if (args.empty())
    return Value::makeNull();
  std::string path = api.resolveString(args[0]);
  std::error_code ec;
  if (!fs::is_directory(path, ec))
    return Value::makeNull();
  std::vector<fs::path> results;
  walkDir(path, results, api);
  auto arr2 = api.makeArray();
  for (const auto &p : results) {
    auto fileObj = createFileObject(p, api);
    api.push(arr2, fileObj);
  }
  return arr2;
});

    // fs.glob(pattern[, dir])
    //   one-arg: `pattern` names paths directly - POSIX glob() with
    //     GLOB_TILDE (~) and GLOB_BRACE ({a,b}). Results sorted; no
    //     matches = [] (a missing directory is not an error).
    //   `**` patterns and the legacy two-arg form: recursive filename
    //     walk; see runGlob above.
    api.registerFunction(
        "fs.glob", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string pattern = api.resolveString(args[0]);
            bool hasDir = args.size() > 1;
            std::string dir = hasDir ? api.resolveString(args[1]) : std::string();
            auto out = runGlob(pattern, dir, hasDir);
            auto arr = api.makeArray();
            for (const auto &s : out)
                api.push(arr, api.makeString(s));
            return arr;
        });

    // fs.glob_many([patterns]) - union of several patterns, de-duplicated
    // and sorted. Each pattern matches like fs.glob's one-arg form.
    api.registerFunction(
        "fs.glob_many", [api](const std::vector<Value> &args) {
            if (args.empty() || !args[0].isArrayId())
                return Value::makeNull();
            std::set<std::string> seen;
            uint32_t n = api.length(args[0]);
            for (uint32_t i = 0; i < n; ++i) {
                std::string p = api.resolveString(api.getAt(args[0], i));
                for (auto &m : runGlob(p, std::string(), false))
                    seen.insert(std::move(m));
            }
            auto arr = api.makeArray();
            for (const auto &s : seen)
                api.push(arr, api.makeString(s));
            return arr;
        });

    // fs.glob_dirs(pattern) - matches that are directories only.
    api.registerFunction(
        "fs.glob_dirs", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string pattern = api.resolveString(args[0]);
            auto arr = api.makeArray();
            for (const auto &s : runGlob(pattern, std::string(), false)) {
                if (globPathIsDir(s))
                    api.push(arr, api.makeString(s));
            }
            return arr;
        });

    // fs.glob_files(pattern) - matches that are not directories.
    api.registerFunction(
        "fs.glob_files", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string pattern = api.resolveString(args[0]);
            auto arr = api.makeArray();
            for (const auto &s : runGlob(pattern, std::string(), false)) {
                if (!globPathIsDir(s))
                    api.push(arr, api.makeString(s));
            }
            return arr;
        });

    // fs.globArgs(pattern[, dir]) - bash-compatible argument globbing: the
    // matches when any exist, otherwise the literal pattern in a one-element
    // array (bash's default behavior for unmatched unquoted globs). This is
    // what the REPL shell layer splices into command argv arrays.
    api.registerFunction(
        "fs.globArgs", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string original = api.resolveString(args[0]);
            std::string pattern = original;
            std::string dir = ".";
            if (args.size() > 1)
                dir = api.resolveString(args[1]);
            splitAbsoluteGlob(pattern, dir, args.size() > 1);
            std::vector<fs::path> results;
            std::error_code ec;
            if (fs::is_directory(dir, ec)) {
                bool recursive = pattern.find("**") != std::string::npos;
                std::string basePattern = pattern;
                if (recursive) {
                    size_t pos = pattern.find("**/");
                    if (pos != std::string::npos) {
                        basePattern = pattern.substr(pos + 3);
                        if (basePattern.empty())
                            basePattern = "*";
                    }
                }
                globSearch(dir, basePattern, recursive, results);
            }
            auto arr = api.makeArray();
            if (results.empty()) {
                api.push(arr, api.makeString(original));
                return arr;
            }
            for (const auto &p : results)
                api.push(arr, api.makeString(p.string()));
            return arr;
        });

    // fs.find(dir, pattern) - recursive search by basename pattern
    // (default "*"). The find/xargs shape:
    //   fs.find(".", "*.txt").filter(fn(p) { fs.size(p) > 1024 })
    api.registerFunction(
        "fs.find", [api](const std::vector<Value> &args) {
            if (args.empty())
                return Value::makeNull();
            std::string dir = api.resolveString(args[0]);
            std::string pattern =
                args.size() > 1 ? api.resolveString(args[1]) : "*";
            std::error_code ec;
            if (!fs::is_directory(dir, ec))
                return Value::makeNull();
            std::vector<fs::path> results;
            globSearch(dir, pattern, true, results);
            auto arr = api.makeArray();
            for (const auto &p : results) {
                api.push(arr, api.makeString(p.string()));
            }
            return arr;
        });

    // fs.watch (inotify-based directory watcher)
    api.registerFunction(
        "fs.watch", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.size() < 2)
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            if (!args[1].isFunctionObjId() && !args[1].isHostFuncId() && !args[1].isClosureId())
                return Value::makeNull();
            auto callback = args[1];
            int inotifyFd = inotify_init1(IN_NONBLOCK);
            if (inotifyFd < 0)
                return Value::makeNull();
            int wd = inotify_add_watch(inotifyFd, path.c_str(),
                IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO);
            if (wd < 0) {
                close(inotifyFd);
                return Value::makeNull();
            }
            auto watchObj = api.makeObject();
            api.setField(watchObj, "fd", api.makeNumber(static_cast<int64_t>(inotifyFd)));
            api.setField(watchObj, "wd", api.makeNumber(static_cast<int64_t>(wd)));
            api.setField(watchObj, "path", api.makeString(path));
            api.setField(watchObj, "callback", callback);
            api.setField(watchObj, "close", api.makeFunctionRef("fs._watchClose"));
  api.registerFunction("fs._watchClose_" + std::to_string(inotifyFd),
                [inotifyFd](const std::vector<Value> &) {
                    close(inotifyFd);
                    return Value::makeBool(true);
                });
            return watchObj;
#else
            (void)args;
            return Value::makeNull();
#endif
        });

    // fs._watchClose (close watch handle)
    api.registerFunction(
        "fs._watchClose", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
  auto fdVal = api.getField(args[0], "fd");
            if (!fdVal.isInt() && !fdVal.isDouble())
                return Value::makeBool(false);
            int fd = fdVal.isInt() ? static_cast<int>(fdVal.asInt())
                                   : static_cast<int>(fdVal.asDouble());
            close(fd);
            return Value::makeBool(true);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // fs.watchTree (recursive directory watcher)
    api.registerFunction(
        "fs.watchTree", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.size() < 2)
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            if (!args[1].isFunctionObjId() && !args[1].isHostFuncId() && !args[1].isClosureId())
                return Value::makeNull();
            auto callback = args[1];
            int inotifyFd = inotify_init1(IN_NONBLOCK);
            if (inotifyFd < 0)
                return Value::makeNull();
            std::vector<int> wds;
            wds.push_back(inotify_add_watch(inotifyFd, path.c_str(),
                IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO));
            std::error_code ec;
            for (const auto &entry : fs::recursive_directory_iterator(path, ec)) {
                if (entry.is_directory()) {
                    wds.push_back(inotify_add_watch(inotifyFd, entry.path().c_str(),
                        IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO));
                }
            }
            auto watchObj = api.makeObject();
            api.setField(watchObj, "fd", api.makeNumber(static_cast<int64_t>(inotifyFd)));
            api.setField(watchObj, "path", api.makeString(path));
            api.setField(watchObj, "callback", callback);
            api.setField(watchObj, "close", api.makeFunctionRef("fs._watchClose"));
            return watchObj;
#else
            (void)args;
            return Value::makeNull();
#endif
        });

    // fs.open (file handle: r, w, w+, a)
    api.registerFunction(
        "fs.open", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty())
                return Value::makeNull();
            std::string path = api.resolveString(args[0]);
            std::string mode = "r";
            if (args.size() > 1) {
                mode = api.resolveString(args[1]);
            }
        int flags;
        if (mode == "r") {
            flags = O_RDONLY | O_NOFOLLOW;
        } else if (mode == "w") {
            flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW;
        } else if (mode == "w+") {
            flags = O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW;
        } else if (mode == "a") {
            flags = O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW;
        } else {
            flags = O_RDONLY | O_NOFOLLOW;
        }
            int fd = ::open(path.c_str(), flags, 0644);
            if (fd < 0)
                return Value::makeNull();

            auto *handle = new FileHandle{fd, path, mode, 0, true};
            getFileHandles().insert(handle);

            auto handleObj = api.makeObject();
            api.setField(handleObj, "name", api.makeString(path));
            api.setField(handleObj, "path", api.makeString(path));
            api.setField(handleObj, "mode", api.makeString(mode));
            api.setField(handleObj, "__handle_ptr",
                api.makeNumber(static_cast<int64_t>(reinterpret_cast<intptr_t>(handle))));

            api.setField(handleObj, "read", api.makeFunctionRef("fs._handleRead"));
            api.setField(handleObj, "write", api.makeFunctionRef("fs._handleWrite"));
            api.setField(handleObj, "prepend", api.makeFunctionRef("fs._handlePrepend"));
            api.setField(handleObj, "append", api.makeFunctionRef("fs._handleAppend"));
            api.setField(handleObj, "seek", api.makeFunctionRef("fs._handleSeek"));
            api.setField(handleObj, "clear", api.makeFunctionRef("fs._handleClear"));
            api.setField(handleObj, "flush", api.makeFunctionRef("fs._handleFlush"));
            api.setField(handleObj, "close", api.makeFunctionRef("fs._handleClose"));
            api.setField(handleObj, "remove", api.makeFunctionRef("fs._handleRemove"));
            return handleObj;
#else
            (void)args;
            return Value::makeNull();
#endif
        });

    // File handle: read(n)
    api.registerFunction(
        "fs._handleRead", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeNull();
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeNull();
            ssize_t n = 4096;
            if (args.size() > 1) {
                if (args[1].isInt()) n = args[1].asInt();
                else if (args[1].isDouble()) n = static_cast<ssize_t>(args[1].asDouble());
            }
            if (n <= 0) {
                struct stat st;
                if (::fstat(handle->fd, &st) == 0)
                    n = st.st_size;
                else
                    n = 4096;
            }
            std::vector<char> buf(n);
            ssize_t bytesRead = ::read(handle->fd, buf.data(), n);
            if (bytesRead < 0)
                return Value::makeNull();
            return api.makeString(std::string(buf.data(), bytesRead));
#else
            (void)args;
            return Value::makeNull();
#endif
        });

    // File handle: write(data)
    api.registerFunction(
        "fs._handleWrite", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.size() < 2 || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            std::string data = api.resolveString(args[1]);
            ssize_t written = ::write(handle->fd, data.c_str(), data.size());
            return Value::makeBool(written >= 0);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: prepend(data)
    api.registerFunction(
        "fs._handlePrepend", [api](const std::vector<Value> &args) {
            if (args.size() < 2 || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            std::string data = api.resolveString(args[1]);
  std::string existing = api.resolveString(
      api.getField(args[0], "path"));
            std::ifstream ifs(existing);
            if (!ifs.is_open())
                return Value::makeBool(false);
            std::string content((std::istreambuf_iterator<char>(ifs)),
                                std::istreambuf_iterator<char>());
            ifs.close();
            std::ofstream ofs(existing, std::ios::trunc);
            if (!ofs.is_open())
                return Value::makeBool(false);
            ofs << data << content;
            return Value::makeBool(true);
        });

    // File handle: append(data)
    api.registerFunction(
        "fs._handleAppend", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.size() < 2 || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            std::string data = api.resolveString(args[1]);
            ::lseek(handle->fd, 0, SEEK_END);
            ssize_t written = ::write(handle->fd, data.c_str(), data.size());
            return Value::makeBool(written >= 0);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: seek(position)
    api.registerFunction(
        "fs._handleSeek", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            off_t pos = 0;
            if (args.size() > 1) {
                if (args[1].isInt()) pos = static_cast<off_t>(args[1].asInt());
                else if (args[1].isDouble()) pos = static_cast<off_t>(args[1].asDouble());
            }
            handle->pos = ::lseek(handle->fd, pos, SEEK_SET);
            return Value::makeBool(true);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: clear()
    api.registerFunction(
        "fs._handleClear", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            if (::ftruncate(handle->fd, 0) != 0)
                return Value::makeBool(false);
            ::lseek(handle->fd, 0, SEEK_SET);
            return Value::makeBool(true);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: flush()
    api.registerFunction(
        "fs._handleFlush", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            return Value::makeBool(::fsync(handle->fd) == 0);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: close()
    api.registerFunction(
        "fs._handleClose", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle || !handle->open)
                return Value::makeBool(false);
            ::close(handle->fd);
  handle->open = false;
  getFileHandles().erase(handle);
  delete handle;
  api.setField(args[0], "__handle_ptr", Value::makeInt(0));
  return Value::makeBool(true);
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // File handle: remove() (close and delete file)
    api.registerFunction(
        "fs._handleRemove", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            if (args.empty() || !args[0].isObjectId())
                return Value::makeBool(false);
            auto *handle = getHandle(args[0], api);
            if (!handle)
                return Value::makeBool(false);
            std::string path = handle->path;
            if (handle->open) {
                ::close(handle->fd);
                handle->open = false;
            }
            getFileHandles().erase(handle);
            delete handle;
            std::error_code ec;
            return Value::makeBool(fs::remove(path, ec));
#else
            (void)args;
            return Value::makeBool(false);
#endif
        });

    // fs.atomicWrite (write to exclusive temp then fsync+rename)
    api.registerFunction(
    "fs.atomicWrite", [api](const std::vector<Value> &args) {
#ifndef _WIN32
        if (args.size() < 2)
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        std::string content = api.resolveString(args[1]);
        std::string tmpPath = path + ".tmp.XXXXXX";
        std::vector<char> tmpBuf(tmpPath.begin(), tmpPath.end());
        tmpBuf.push_back('\0');
        int fd = ::mkstemp(tmpBuf.data());
        if (fd < 0)
            return Value::makeBool(false);
        ssize_t written = ::write(fd, content.data(), content.size());
        if (written < 0 || static_cast<size_t>(written) != content.size()) {
            ::close(fd);
            ::unlink(tmpBuf.data());
            return Value::makeBool(false);
        }
        if (::fsync(fd) != 0) {
            ::close(fd);
            ::unlink(tmpBuf.data());
            return Value::makeBool(false);
        }
        ::close(fd);
        std::error_code ec;
        fs::rename(tmpBuf.data(), path, ec);
        if (ec) {
            ::unlink(tmpBuf.data());
            return Value::makeBool(false);
        }
        return Value::makeBool(true);
#else
        if (args.size() < 2)
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        std::string content = api.resolveString(args[1]);
        std::string tmpPath = path + ".tmp." + std::to_string(::getpid());
        {
            std::ofstream file(tmpPath);
            if (!file.is_open())
                return Value::makeBool(false);
            file << content;
            if (!file.flush())
                return Value::makeBool(false);
        }
        std::error_code ec;
        fs::rename(tmpPath, path, ec);
        return Value::makeBool(!ec);
#endif
    });

    // fs.tempFile (create temporary file, returns {path, fd})
    api.registerFunction(
        "fs.tempFile", [api](const std::vector<Value> &args) {
#ifndef _WIN32
            std::string tmpl = "/tmp/havel_XXXXXX";
            if (!args.empty()) {
                tmpl = api.resolveString(args[0]);
            }
            std::vector<char> tmplBuf(tmpl.begin(), tmpl.end());
            tmplBuf.push_back('\0');
            int fd = ::mkstemp(tmplBuf.data());
            if (fd < 0)
                return Value::makeNull();
            std::string resultPath(tmplBuf.data());
            auto obj = api.makeObject();
            api.setField(obj, "path", api.makeString(resultPath));
            api.setField(obj, "fd", api.makeNumber(static_cast<int64_t>(fd)));
            api.setField(obj, "read", api.makeFunctionRef("fs._handleRead"));
            api.setField(obj, "write", api.makeFunctionRef("fs._handleWrite"));
            api.setField(obj, "close", api.makeFunctionRef("fs._handleClose"));

            auto *handle = new FileHandle{fd, resultPath, "w+", 0, true};
            getFileHandles().insert(handle);
            api.setField(obj, "__handle_ptr",
                api.makeNumber(reinterpret_cast<intptr_t>(handle)));
            return obj;
#else
            (void)args;
            return Value::makeNull();
#endif
        });

    // fs.lock (advisory file lock via flock - fd stays open)
    api.registerFunction(
    "fs.lock", [api](const std::vector<Value> &args) {
#ifndef _WIN32
        if (args.empty())
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
        if (fd < 0)
            return Value::makeBool(false);
        int ret = ::flock(fd, LOCK_EX);
        if (ret != 0) {
            ::close(fd);
            return Value::makeBool(false);
        }
        std::lock_guard<std::mutex> lk(getFileLockMutex());
        getLockedFiles()[path] = LockEntry(fd);
        return Value::makeBool(true);
#else
        (void)args;
        return Value::makeBool(false);
#endif
    });

    // fs.tryLock (non-blocking advisory file lock - fd stays open)
    api.registerFunction(
    "fs.tryLock", [api](const std::vector<Value> &args) {
#ifndef _WIN32
        if (args.empty())
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW, 0644);
        if (fd < 0)
            return Value::makeBool(false);
        int ret = ::flock(fd, LOCK_EX | LOCK_NB);
        if (ret != 0) {
            ::close(fd);
            return Value::makeBool(false);
        }
        std::lock_guard<std::mutex> lk(getFileLockMutex());
        getLockedFiles()[path] = LockEntry(fd);
        return Value::makeBool(true);
#else
        (void)args;
        return Value::makeBool(false);
#endif
    });

    // fs.isLocked
    api.registerFunction(
    "fs.isLocked", [api](const std::vector<Value> &args) {
        if (args.empty())
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        std::lock_guard<std::mutex> lk(getFileLockMutex());
        return Value::makeBool(getLockedFiles().count(path) > 0);
    });

    // fs.unlock (release advisory file lock and close fd)
    api.registerFunction(
    "fs.unlock", [api](const std::vector<Value> &args) {
#ifndef _WIN32
        if (args.empty())
            return Value::makeBool(false);
        std::string path = api.resolveString(args[0]);
        std::lock_guard<std::mutex> lk(getFileLockMutex());
        auto it = getLockedFiles().find(path);
        if (it == getLockedFiles().end())
            return Value::makeBool(false);
        if (it->second.fd >= 0) {
            ::flock(it->second.fd, LOCK_UN);
            ::close(it->second.fd);
        }
        getLockedFiles().erase(it);
        return Value::makeBool(true);
#else
        (void)args;
        return Value::makeBool(false);
#endif
    });

  // Create fs namespace object
  auto fsObj = api.makeObject();

    api.setField(fsObj, "exists", api.makeFunctionRef("fs.exists"));
    api.setField(fsObj, "writable", api.makeFunctionRef("fs.writable"));
    api.setField(fsObj, "isDir", api.makeFunctionRef("fs.isDir"));
    api.setField(fsObj, "isFile", api.makeFunctionRef("fs.isFile"));
    api.setField(fsObj, "isSymlink", api.makeFunctionRef("fs.isSymlink"));
    api.setField(fsObj, "size", api.makeFunctionRef("fs.size"));
    api.setField(fsObj, "read", api.makeFunctionRef("fs.read"));
    api.setField(fsObj, "readDir", api.makeFunctionRef("fs.readDir"));
    api.setField(fsObj, "readLines", api.makeFunctionRef("fs.readLines"));
    api.setField(fsObj, "write", api.makeFunctionRef("fs.write"));
    api.setField(fsObj, "append", api.makeFunctionRef("fs.append"));
    api.setField(fsObj, "touch", api.makeFunctionRef("fs.touch"));
    api.setField(fsObj, "mkdir", api.makeFunctionRef("fs.mkdir"));
    api.setField(fsObj, "mkdirAll", api.makeFunctionRef("fs.mkdirAll"));
    api.setField(fsObj, "delete", api.makeFunctionRef("fs.delete"));
    api.setField(fsObj, "rm", api.makeFunctionRef("fs.rm"));
    api.setField(fsObj, "remove", api.makeFunctionRef("fs.remove"));
    api.setField(fsObj, "remove_all", api.makeFunctionRef("fs.remove_all"));
    api.setField(fsObj, "copy", api.makeFunctionRef("fs.copy"));
    api.setField(fsObj, "copyDir", api.makeFunctionRef("fs.copyDir"));
    api.setField(fsObj, "move", api.makeFunctionRef("fs.move"));
    api.setField(fsObj, "rename", api.makeFunctionRef("fs.rename"));
    api.setField(fsObj, "rmdir", api.makeFunctionRef("fs.rmdir"));
    api.setField(fsObj, "stat", api.makeFunctionRef("fs.stat"));
    api.setField(fsObj, "symlink", api.makeFunctionRef("fs.symlink"));
    api.setField(fsObj, "readlink", api.makeFunctionRef("fs.readlink"));
    api.setField(fsObj, "chmod", api.makeFunctionRef("fs.chmod"));
    api.setField(fsObj, "walk", api.makeFunctionRef("fs.walk"));
    api.setField(fsObj, "traverse", api.makeFunctionRef("fs.traverse"));
    api.setField(fsObj, "glob", api.makeFunctionRef("fs.glob"));
    api.setField(fsObj, "glob_many", api.makeFunctionRef("fs.glob_many"));
    api.setField(fsObj, "glob_dirs", api.makeFunctionRef("fs.glob_dirs"));
    api.setField(fsObj, "glob_files", api.makeFunctionRef("fs.glob_files"));
    api.setField(fsObj, "watch", api.makeFunctionRef("fs.watch"));
    api.setField(fsObj, "watchTree", api.makeFunctionRef("fs.watchTree"));
    api.setField(fsObj, "open", api.makeFunctionRef("fs.open"));
    api.setField(fsObj, "atomicWrite", api.makeFunctionRef("fs.atomicWrite"));
    api.setField(fsObj, "tempFile", api.makeFunctionRef("fs.tempFile"));
    api.setField(fsObj, "lock", api.makeFunctionRef("fs.lock"));
    api.setField(fsObj, "tryLock", api.makeFunctionRef("fs.tryLock"));
    api.setField(fsObj, "isLocked", api.makeFunctionRef("fs.isLocked"));
    api.setField(fsObj, "unlock", api.makeFunctionRef("fs.unlock"));

    api.setGlobal("fs", fsObj);
}

} // namespace havel::stdlib

#ifdef HAVEL_MODULE_PLUGIN
#include "c/ModulePlugin.h"

HAVEL_MODULE_PLUGIN_IMPL(fs, "1.0.0", "Filesystem operations stdlib module",
    havel::stdlib::registerFsModule(*api);
)
#endif
