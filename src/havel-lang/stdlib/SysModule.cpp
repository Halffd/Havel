/* SysModule.cpp - VM-native stdlib module (system information) */
#include "SysModule.hpp"
#include "../../utils/Logger.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <signal.h>
#include <spawn.h>
#else
#include <windows.h>
#include <tlhelp32.h>
#endif

#include "havel-lang/core/Value.hpp"
#include "havel-lang/runtime/concurrency/Fiber.hpp"
#ifdef HAVEL_ENABLE_LLVM
#include "havel-lang/compiler/BytecodeOrcJIT.h"
#endif
#include "core/process/Launcher.hpp"
#include "host/process/ProcessService.hpp"
#include "utils/SafeExec.hpp"

using havel::compiler::Value;
using havel::compiler::VMApi;

namespace fs = std::filesystem;

namespace havel::stdlib {

static std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\n\r");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\n\r");
  return s.substr(a, b - a + 1);
}

static std::string toLower(const std::string& s) {
  std::string r = s;
  std::transform(r.begin(), r.end(), r.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return r;
}

static std::string runCmd(const char* cmd) {
  FILE* pipe = popen(cmd, "r");
  if (!pipe) return "";
  char buf[512];
  std::string result;
  while (fgets(buf, sizeof(buf), pipe)) result += buf;
  pclose(pipe);
  return trim(result);
}

static std::string readFile(const std::string& path) {
  std::ifstream f(path);
  std::string line;
  if (f && std::getline(f, line)) return trim(line);
  return "";
}

static std::string readFileField(const std::string& path, const std::string& prefix) {
  std::ifstream f(path);
  std::string line;
  while (f && std::getline(f, line)) {
    if (line.compare(0, prefix.size(), prefix) == 0) {
      auto val = line.substr(prefix.size());
      size_t start = val.find_first_not_of(" \t:");
      if (start != std::string::npos) return trim(val.substr(start));
    }
  }
  return "";
}

#ifndef _WIN32
static std::mutex g_spawnMutex;
static std::unordered_map<int64_t, std::pair<int, int>> g_spawnPipes;
#endif

// Stringify one argv element. Non-string values are accepted and stringified
// (numbers, booleans) instead of being rejected: process.run and
// process.pipe share this rule so the two entry points cannot drift.
static std::string procArgString(const VMApi &api, const Value &v) {
  if (v.isNull())
    return "";
  if (v.isStringId() || v.isStringValId())
    return api.toString(v);
  if (v.isInt())
    return std::to_string(v.asInt());
  if (v.isDouble()) {
    std::ostringstream ss;
    ss << v.asDouble();
    return ss.str();
  }
  if (v.isBool())
    return v.asBool() ? "true" : "false";
  return api.toString(v);
}

void registerSysModule(const VMApi &api) {
  api.registerFunction("sys.platform",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#if defined(__linux__)
                         return api.makeString("linux");
#elif defined(__APPLE__)
                         return api.makeString("macos");
#elif defined(_WIN32)
                         return api.makeString("windows");
#else
                         return api.makeString("unknown");
#endif
                       });

  api.registerFunction("sys.arch",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#if defined(__x86_64__) || defined(_M_X64)
                         return api.makeString("x86_64");
#elif defined(__aarch64__) || defined(_M_ARM64)
                         return api.makeString("aarch64");
#elif defined(__i386__) || defined(_M_IX86)
                         return api.makeString("x86");
#elif defined(__arm__)
                         return api.makeString("arm");
#else
                         return api.makeString("unknown");
#endif
                       });

  api.registerFunction("sys.version",
                       [api](const std::vector<Value> &args) {
                         (void)args;
                         return api.makeString("0.1.0");
                       });

  api.registerFunction("sys.argv",
                       [api](const std::vector<Value> &args) {
                         (void)args;
  auto arr = api.makeArray();
  for (const auto& a : api.vm().getProgramArgs())
  api.push(arr, api.makeString(a));
  return arr;
                       });

  // Cooperative shutdown: modules/std/{sys,process,os}.hv's exit() route
  // here instead of libc exit() via FFI (raw exit mid-goroutine deadlocks
  // in static destructors). The module-namespace ref "sys.exit" resolves
  // against THIS registration, not the VM-global "sys.exit" that
  // VMHostFunctions registers, so both must exist and both must set the
  // same flag + code.
  api.registerFunction("sys.exit",
                       [api](const std::vector<Value> &args) {
                         int exit_code = 0;
                         if (!args.empty() && args[0].isInt()) {
                           exit_code = static_cast<int>(args[0].asInt());
                         }
                         api.vm().requestExit(exit_code);
                         return Value::makeNull();
                       });


  api.registerFunction("sys.env",
                       [api](const std::vector<Value> &args) {
                         if (args.empty())
                           return Value::makeNull();
                         std::string name = api.resolveString(args[0]);
                         const char *val = std::getenv(name.c_str());
                         if (!val)
                           return Value::makeNull();
                         return api.makeString(val);
                       });

  api.registerFunction("sys.envAll",
                       [api](const std::vector<Value> &args) {
                         (void)args;
  auto obj = api.makeObject();
#ifndef _WIN32
  extern char **environ;
  if (::environ) {
    for (int i = 0; ::environ[i]; i++) {
      std::string entry(::environ[i]);
      auto eq = entry.find('=');
      if (eq != std::string::npos) {
        std::string key = entry.substr(0, eq);
        std::string val = entry.substr(eq + 1);
        api.setField(obj, key, api.makeString(val));
      }
    }
  }
#endif
  return obj;
});

  api.registerFunction("sys.cwd",
                       [api](const std::vector<Value> &args) {
                         (void)args;
  return api.makeString(
      std::filesystem::current_path().string());
});

  api.registerFunction("sys.pid",
                       [](const std::vector<Value> &args) {
                         (void)args;
#ifndef _WIN32
                         return Value(static_cast<int64_t>(getpid()));
#else
                         return Value(static_cast<int64_t>(GetCurrentProcessId()));
#endif
                       });

  api.registerFunction("sys.ppid",
                       [](const std::vector<Value> &args) {
                         (void)args;
#ifndef _WIN32
                         return Value(static_cast<int64_t>(getppid()));
#else
                         // Best-effort parent PID on Windows via ToolHelp snapshot.
                         DWORD current = GetCurrentProcessId();
                         DWORD parent = 0;
                         HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                         if (snapshot != INVALID_HANDLE_VALUE) {
                           PROCESSENTRY32 pe{};
                           pe.dwSize = sizeof(pe);
                           if (Process32First(snapshot, &pe)) {
                             do {
                               if (pe.th32ProcessID == current) {
                                 parent = pe.th32ParentProcessID;
                                 break;
                               }
                             } while (Process32Next(snapshot, &pe));
                           }
                           CloseHandle(snapshot);
                         }
                         return Value(static_cast<int64_t>(parent));
#endif
                       });

  api.registerFunction("__proc.pid",
                       [](const std::vector<Value> &args) {
                         (void)args;
#ifndef _WIN32
                         return Value(static_cast<int64_t>(getpid()));
#else
                         return Value(static_cast<int64_t>(GetCurrentProcessId()));
#endif
                       });

  api.registerFunction("__proc.ppid",
                       [](const std::vector<Value> &args) {
                         (void)args;
#ifndef _WIN32
                         return Value(static_cast<int64_t>(getppid()));
#else
                         DWORD current = GetCurrentProcessId();
                         DWORD parent = 0;
                         HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
                         if (snapshot != INVALID_HANDLE_VALUE) {
                           PROCESSENTRY32 pe{};
                           pe.dwSize = sizeof(pe);
                           if (Process32First(snapshot, &pe)) {
                             do {
                               if (pe.th32ProcessID == current) {
                                 parent = pe.th32ParentProcessID;
                                 break;
                               }
                             } while (Process32Next(snapshot, &pe));
                           }
                           CloseHandle(snapshot);
                         }
                         return Value(static_cast<int64_t>(parent));
#endif
                       });

    // Register exit cleanup callbacks
    static std::vector<std::function<void()>>* g_exitCleanups = nullptr;
    if (!g_exitCleanups) {
        g_exitCleanups = new std::vector<std::function<void()>>();
    }
    api.registerFunction("sys.registerExitCleanup",
        [&api](const std::vector<Value> &args) -> Value {
        if (args.empty() || !args[0].isFunctionObjId()) {
            return Value::makeNull();
        }
        uint32_t funcId = static_cast<uint32_t>(args[0].asInt());
        if (g_exitCleanups) {
            g_exitCleanups->push_back([&api, funcId]() {
                try {
                    api.vm().callFunction(funcId, {});
                } catch (...) {
                    // Ignore errors in cleanup
                }
            });
        }
        return Value::makeNull();
    });

  api.registerFunction("sys.hostname",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#ifndef _WIN32
                         char buf[256];
                         if (gethostname(buf, sizeof(buf)) != 0)
                           buf[0] = '\0';
                         return api.makeString(std::string(buf));
#else
                         char buf[256];
                         DWORD size = static_cast<DWORD>(sizeof(buf));
                         if (!GetComputerNameA(buf, &size)) {
                           buf[0] = '\0';
                         }
                         return api.makeString(std::string(buf));
#endif
                       });

  api.registerFunction("sys.username",
                       [api](const std::vector<Value> &args) {
                         (void)args;
                         const char *user = std::getenv("USER");
                         if (!user)
                           user = std::getenv("LOGNAME");
#ifndef _WIN32
                         if (!user) {
                           char *login = getlogin();
                           if (login)
                             user = login;
                         }
#else
                         if (!user)
                           user = std::getenv("USERNAME");
#endif
  return api.makeString(user ? std::string(user) : "");
});

  api.registerFunction("sys.home",
                       [api](const std::vector<Value> &args) {
                         (void)args;
                         const char *home = std::getenv("HOME");
                         if (!home)
                           home = std::getenv("USERPROFILE");
  return api.makeString(home ? std::string(home) : "");
});

  api.registerFunction("sys.tmpdir",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#ifdef _WIN32
                         const char *tmp = std::getenv("TEMP");
                         if (!tmp)
                           tmp = std::getenv("TMP");
                         return api.makeString(tmp ? std::string(tmp) : "C:\\Windows\\Temp");
#else
                         return api.makeString("/tmp");
#endif
                       });

  api.registerFunction("sys.shell",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#ifdef _WIN32
                         const char *sh = std::getenv("ComSpec");
                         if (!sh)
                           sh = "cmd.exe";
#else
                         const char *sh = std::getenv("SHELL");
#endif
                         return api.makeString(sh ? std::string(sh) : "");
                       });

  api.registerFunction("sys.uptime",
                       [](const std::vector<Value> &args) {
                         (void)args;
                         double uptime_secs = 0.0;
#if defined(__linux__)
                         FILE *f = fopen("/proc/uptime", "r");
                         if (f) {
                           fscanf(f, "%lf", &uptime_secs);
                           fclose(f);
                         }
#endif
                         return Value(uptime_secs);
                       });

  api.registerFunction("jit.last_error",
                       [api](const std::vector<Value> &args) {
                         (void)args;
#ifdef HAVEL_ENABLE_LLVM
                         return api.makeString(havel::compiler::BytecodeOrcJIT::lastError());
#else
                         return api.makeString("");
#endif
                       });

  api.registerFunction("jit.clear_error",
                       [](const std::vector<Value> &args) {
                         (void)args;
#ifdef HAVEL_ENABLE_LLVM
                         havel::compiler::BytecodeOrcJIT::clearLastError();
#endif
                         return Value::makeNull();
                       });

  auto sysObj = api.makeObject();
  api.setField(sysObj, "platform", api.makeFunctionRef("sys.platform"));
  api.setField(sysObj, "arch", api.makeFunctionRef("sys.arch"));
  api.setField(sysObj, "version", api.makeFunctionRef("sys.version"));
  api.setField(sysObj, "argv", api.makeFunctionRef("sys.argv"));
  api.setField(sysObj, "env", api.makeFunctionRef("sys.env"));
  api.setField(sysObj, "envAll", api.makeFunctionRef("sys.envAll"));
  api.setField(sysObj, "cwd", api.makeFunctionRef("sys.cwd"));
  api.setField(sysObj, "pid", api.makeFunctionRef("sys.pid"));
  api.setField(sysObj, "ppid", api.makeFunctionRef("sys.ppid"));
  api.setField(sysObj, "exit", api.makeFunctionRef("sys.exit"));
  api.setField(sysObj, "hostname", api.makeFunctionRef("sys.hostname"));
  api.setField(sysObj, "username", api.makeFunctionRef("sys.username"));
  api.setField(sysObj, "home", api.makeFunctionRef("sys.home"));
  api.setField(sysObj, "tmpdir", api.makeFunctionRef("sys.tmpdir"));
  api.setField(sysObj, "shell", api.makeFunctionRef("sys.shell"));
  api.setField(sysObj, "uptime", api.makeFunctionRef("sys.uptime"));

  // Load the Havel-side layer (modules/std/sys.hv) and merge its exports
  // into the namespace object above.
  //
  // Without this, the native `sys` namespace exposed ONLY the 16 fields set
  // above. windowManager(), os(), kernel(), desktopEnv() and
  // displayProtocol() are defined in modules/std/sys.hv and never reached
  // the namespace object, so `sys.windowManager()` was null - which is what
  // made ~/scripts/havel/start.hv line 67 (`wm = sys.windowManager.lower()`)
  // print `wm: null`.
  //
  // Every other native module already loads its .hv layer this way
  // (ArrayModule, ShellModule, MathModule, ObjectModule, TypeModule, ...);
  // SysModule was the one that did not.
  //
  // Fields are merged onto the namespace object only - unlike ArrayModule,
  // the module's exports are NOT published as bare globals: sys.hv exports
  // names like os, kernel, arch, version, pid and home, and binding those
  // globally would clobber builtins the script author may rely on.
  Value sysExports;
  try {
    sysExports = api.vm().loadModule("sys");
  } catch (...) {
  }
  if (sysExports.isObjectId()) {
    auto *sysHvObj = api.vm().getHeap().object(sysExports.asObjectId());
    if (sysHvObj) {
      for (const auto &[name, value] : *sysHvObj) {
        if (name.empty() || name[0] == '_')
          continue;
        // A field this function already registered is a NATIVE host function
        // and must win. sys.hv defines platform()/arch()/... as thin
        // delegators (`fn platform() { sys.platform() }`) that resolve
        // against this very namespace object, so letting a wrapper replace
        // the native field closed the loop: sys.platform() called the
        // wrapper, which called sys.platform() on the same object ->
        // "module wrapper execution depth exceeded (max 50)".
        if (api.hasField(sysObj, name))
          continue;
        api.setField(sysObj, name, value);
      }
    }
  }

  api.setGlobal("sys", sysObj);

  auto jitObj = api.makeObject();
  api.setField(jitObj, "last_error", api.makeFunctionRef("jit.last_error"));
  api.setField(jitObj, "clear_error", api.makeFunctionRef("jit.clear_error"));
  api.setGlobal("jit", jitObj);

  // ========================================================================
  // system.detect - detect OS, display protocol, window manager, etc.
  // ========================================================================
  api.registerFunction("system.detect", [api](const std::vector<Value>&) {
    auto obj = api.makeObject();

    std::string os = "Unknown";
    std::string kernel;
    std::string arch;
    std::string hostname;
    std::string displayProtocol = "Unknown";
    std::string display;
    std::string windowManager = "unknown";
    std::string desktopEnv;
    double uptime = 0.0;

#ifndef _WIN32
    struct utsname uts;
    if (uname(&uts) == 0) {
      kernel = uts.release;
      arch = uts.machine;
      hostname = uts.nodename;
    }

#ifdef __linux__
    os = "Linux";

    // Uptime
    auto upStr = readFile("/proc/uptime");
    if (!upStr.empty()) {
      try { uptime = std::stod(upStr); } catch (...) {}
    }

    // Display protocol
    const char* xdgSession = std::getenv("XDG_SESSION_TYPE");
    if (xdgSession) {
      std::string sl = toLower(xdgSession);
      if (sl.find("wayland") != std::string::npos)
        displayProtocol = "Wayland";
      else if (sl.find("x11") != std::string::npos || sl.find("xorg") != std::string::npos)
        displayProtocol = "X11";
      else
        displayProtocol = xdgSession;
    } else {
      const char* d = std::getenv("DISPLAY");
      if (d && d[0]) displayProtocol = "X11";
    }

    const char* disp = std::getenv("DISPLAY");
    if (disp) display = disp;

    // Window manager detection
    const char* xdgDesktop = std::getenv("XDG_CURRENT_DESKTOP");
    if (xdgDesktop) desktopEnv = xdgDesktop;

    // Try to detect WM via process list
    windowManager = runCmd("bash -c '"
      "if pgrep -x hyprland >/dev/null 2>&1; then echo hyprland; "
      "elif pgrep -x mutter >/dev/null 2>&1; then echo gnome; "
      "elif pgrep -x kwin_wayland >/dev/null 2>&1; then echo \"kde plasma\"; "
      "elif pgrep -x kwin_x11 >/dev/null 2>&1; then echo \"kde plasma\"; "
      "elif pgrep -x i3 >/dev/null 2>&1; then echo i3; "
      "elif pgrep -x sway >/dev/null 2>&1; then echo sway; "
      "elif pgrep -x xfwm4 >/dev/null 2>&1; then echo xfce; "
      "elif pgrep -x compiz >/dev/null 2>&1; then echo compiz; "
      "elif pgrep -x cinnamon-sessio >/dev/null 2>&1; then echo cinnamon; "
      "elif pgrep -x wayfire >/dev/null 2>&1; then echo wayfire; "
      "elif pgrep -x openbox >/dev/null 2>&1; then echo openbox; "
      "elif pgrep -x bspwm >/dev/null 2>&1; then echo bspwm; "
      "elif pgrep -x dwm >/dev/null 2>&1; then echo dwm; "
      "elif pgrep -x awesome >/dev/null 2>&1; then echo awesome; "
      "else echo unknown; fi'");

    // Fallback: try XDG desktop env as WM hint
    if (windowManager == "unknown" && xdgDesktop) {
      std::string dl = toLower(xdgDesktop);
      if (dl.find("gnome") != std::string::npos) windowManager = "gnome";
      else if (dl.find("kde") != std::string::npos) windowManager = "kde plasma";
      else if (dl.find("xfce") != std::string::npos) windowManager = "xfce";
      else if (dl.find("cinnamon") != std::string::npos) windowManager = "cinnamon";
    }
#elif __APPLE__
    os = "MacOS";
    windowManager = "quartz";
    displayProtocol = "Quartz";
#elif __FreeBSD__ || __OpenBSD__ || __NetBSD__
    os = "BSD";
#else
    os = "Unknown";
#endif
#else
    os = "Windows";
    arch = "x86_64";
    char hbuf[256];
    DWORD hsz = sizeof(hbuf);
    if (GetComputerNameA(hbuf, &hsz)) hostname = hbuf;
    windowManager = "dwm";
    displayProtocol = "Win32";
#endif

    const char* shell = std::getenv("SHELL");
    const char* user = std::getenv("USER");
    if (!user) user = std::getenv("LOGNAME");
    const char* home = std::getenv("HOME");
#ifndef _WIN32
    if (!home) home = std::getenv("USERPROFILE");
#endif

    api.setField(obj, "os", api.makeString(os));
    api.setField(obj, "kernel", api.makeString(kernel));
    api.setField(obj, "arch", api.makeString(arch));
    api.setField(obj, "hostname", api.makeString(hostname));
    api.setField(obj, "shell", api.makeString(shell ? shell : ""));
    api.setField(obj, "user", api.makeString(user ? user : ""));
    api.setField(obj, "home", api.makeString(home ? home : ""));
    api.setField(obj, "displayProtocol", api.makeString(displayProtocol));
    api.setField(obj, "display", display.empty() ? Value::makeNull() : api.makeString(display));
    api.setField(obj, "windowManager", api.makeString(windowManager));
    api.setField(obj, "desktopEnv", desktopEnv.empty() ? Value::makeNull() : api.makeString(desktopEnv));
    api.setField(obj, "uptime", Value(uptime));

    return obj;
  });

  // ========================================================================
  // system.hardware - detect CPU, GPU, RAM, storage, etc.
  // ========================================================================
  api.registerFunction("system.hardware", [api](const std::vector<Value>&) {
    auto obj = api.makeObject();

    std::string cpu;
    int cpuCores = 0;
    int cpuThreads = 0;
    double cpuFreq = 0.0;
    uint64_t ramTotal = 0;
    uint64_t ramUsed = 0;
    uint64_t ramFree = 0;
    uint64_t swapTotal = 0;
    uint64_t swapUsed = 0;
    uint64_t swapFree = 0;
    std::string gpu;
    std::string motherboard;
    std::string bios;
    double cpuTemp = 0.0;
    double gpuTemp = 0.0;

#ifdef __linux__
    // CPU model from /proc/cpuinfo
    cpu = readFileField("/proc/cpuinfo", "model name");
    if (cpu.empty()) cpu = readFileField("/proc/cpuinfo", "Hardware");

    // CPU cores (physical)
    cpuCores = 0;
    {
      std::ifstream f("/proc/cpuinfo");
      std::string line;
      while (f && std::getline(f, line)) {
        if (line.find("core id") == 0) cpuCores++;
      }
      if (cpuCores == 0) cpuCores = 1;
    }

    // CPU threads
    cpuThreads = 0;
    {
      std::ifstream f("/proc/cpuinfo");
      std::string line;
      while (f && std::getline(f, line)) {
        if (line.find("processor") == 0) cpuThreads++;
      }
      if (cpuThreads == 0) cpuThreads = cpuCores;
    }

    // CPU frequency from /sys
    {
      auto freqStr = readFile("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq");
      if (freqStr.empty()) freqStr = readFile("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq");
      if (!freqStr.empty()) {
        try { cpuFreq = std::stod(freqStr) / 1000.0; } catch (...) {}
      }
    }

    // Memory from /proc/meminfo
    {
      std::ifstream f("/proc/meminfo");
      std::string line;
      while (f && std::getline(f, line)) {
        if (line.find("MemTotal:") == 0) {
          try { ramTotal = std::stoull(line.substr(10)) * 1024; } catch (...) {}
        } else if (line.find("MemAvailable:") == 0) {
          try { ramFree = std::stoull(line.substr(14)) * 1024; } catch (...) {}
        } else if (line.find("SwapTotal:") == 0) {
          try { swapTotal = std::stoull(line.substr(11)) * 1024; } catch (...) {}
        } else if (line.find("SwapFree:") == 0) {
          try { swapFree = std::stoull(line.substr(10)) * 1024; } catch (...) {}
        }
      }
      ramUsed = (ramTotal > ramFree) ? (ramTotal - ramFree) : 0;
      swapUsed = (swapTotal > swapFree) ? (swapTotal - swapFree) : 0;
    }

    // GPU
    gpu = runCmd("lspci 2>/dev/null | grep -i 'vga\\|3d\\|display' | head -1 | cut -d':' -f3-");
    if (gpu.empty()) gpu = "Unknown";
    else gpu = trim(gpu);

    // Motherboard
    {
      std::string vendor = readFile("/sys/class/dmi/id/board_vendor");
      std::string name = readFile("/sys/class/dmi/id/board_name");
      if (!vendor.empty() && !name.empty()) motherboard = vendor + " " + name;
    }
    if (motherboard.empty()) motherboard = "Unknown";

    // BIOS
    bios = readFile("/sys/class/dmi/id/bios_version");
    if (bios.empty()) bios = "Unknown";

    // CPU temp
    {
      auto tempStr = readFile("/sys/class/thermal/thermal_zone0/temp");
      if (!tempStr.empty()) {
        try { cpuTemp = std::stod(tempStr) / 1000.0; } catch (...) {}
      }
    }
#endif

    api.setField(obj, "cpu", api.makeString(cpu));
    api.setField(obj, "cpuCores", Value::makeInt(static_cast<int64_t>(cpuCores)));
    api.setField(obj, "cpuThreads", Value::makeInt(static_cast<int64_t>(cpuThreads)));
    api.setField(obj, "cpuFrequency", Value::makeDouble(cpuFreq));
    api.setField(obj, "cpuUsage", Value::makeDouble(0.0));
    api.setField(obj, "gpu", api.makeString(gpu));
    api.setField(obj, "gpuTemperature", Value::makeDouble(gpuTemp));
    api.setField(obj, "ramTotal", Value::makeInt(static_cast<int64_t>(ramTotal)));
    api.setField(obj, "ramUsed", Value::makeInt(static_cast<int64_t>(ramUsed)));
    api.setField(obj, "ramFree", Value::makeInt(static_cast<int64_t>(ramFree)));
    api.setField(obj, "swapTotal", Value::makeInt(static_cast<int64_t>(swapTotal)));
    api.setField(obj, "swapUsed", Value::makeInt(static_cast<int64_t>(swapUsed)));
    api.setField(obj, "swapFree", Value::makeInt(static_cast<int64_t>(swapFree)));
    api.setField(obj, "motherboard", api.makeString(motherboard));
    api.setField(obj, "bios", api.makeString(bios));
    api.setField(obj, "cpuTemperature", Value::makeDouble(cpuTemp));

    // Storage array
    auto storageArr = api.makeArray();
#ifdef __linux__
    {
      FILE* pipe = popen("lsblk -nd -o NAME,MODEL,SIZE,TYPE,MOUNTPOINT,FSTYPE,AVAIL -b 2>/dev/null", "r");
      if (pipe) {
        char buf[1024];
        while (fgets(buf, sizeof(buf), pipe)) {
          std::string line = trim(buf);
          if (line.empty()) continue;
          std::istringstream iss(line);
          std::string name, model, size, type, mount, fstype, avail;
          iss >> name >> model >> size >> type >> mount >> fstype >> avail;
          if (type != "disk") continue;

          auto sobj = api.makeObject();
          api.setField(sobj, "name", api.makeString(name));
          api.setField(sobj, "model", api.makeString(model.empty() ? "Unknown" : model));
          uint64_t sz = 0;
          try { sz = std::stoull(size); } catch (...) {}
          api.setField(sobj, "size", Value::makeInt(static_cast<int64_t>(sz)));

          uint64_t used = 0, freeB = 0;
          if (!mount.empty() && mount != "none" && mount != "[SWAP]") {
            try { freeB = std::stoull(avail); } catch (...) {}
            used = (sz > freeB) ? (sz - freeB) : 0;
          }
          api.setField(sobj, "used", Value::makeInt(static_cast<int64_t>(used)));
          api.setField(sobj, "free", Value::makeInt(static_cast<int64_t>(freeB)));

          std::string dtype = "Unknown";
          if (name.find("nvme") != std::string::npos) dtype = "NVMe";
          else if (name.find("sd") != std::string::npos) dtype = "SSD";
          api.setField(sobj, "type", api.makeString(dtype));
          api.setField(sobj, "mountPoint", api.makeString(mount == "none" ? "" : mount));
          api.setField(sobj, "filesystem", api.makeString(fstype));

          api.push(storageArr, sobj);
        }
        pclose(pipe);
      }
    }
#endif
    api.setField(obj, "storage", storageArr);

    return obj;
  });

  // ========================================================================
  // process.find - find PIDs by name
  // ========================================================================
api.registerFunction("__proc.find", [api](const std::vector<Value>& args) {
    if (args.empty())
        throw std::runtime_error("__proc.find() requires a process name");
    std::string name = api.resolveString(args[0]);
#ifndef _WIN32
    auto pids = havel::utils::findProcessesByName(name);
    auto arr = api.makeArray();
    for (pid_t pid : pids) {
        api.push(arr, Value::makeInt(static_cast<int64_t>(pid)));
    }
    return arr;
#else
    return api.makeArray();
#endif
});

  // ========================================================================
  // process.exists - check if process is running (by name or PID)
  // ========================================================================
  api.registerFunction("__proc.exists", [api](const std::vector<Value>& args) {
    if (args.empty())
      throw std::runtime_error("__proc.exists() requires a process name or PID");
#ifndef _WIN32
    if (args[0].isInt()) {
      pid_t pid = static_cast<pid_t>(args[0].asInt());
      if (kill(pid, 0) != 0)
        return Value::makeBool(false);
      // kill(pid, 0) also succeeds on a ZOMBIE: the /proc entry stays until
      // the parent reaps it. A child this process spawned and killed is
      // exactly that, so without a state check "is it running?" stayed true
      // for every process we had already killed and never waited for.
      char procPath[64];
      snprintf(procPath, sizeof(procPath), "/proc/%d/stat", (int)pid);
      std::ifstream statFile(procPath);
      if (!statFile.is_open())
        return Value::makeBool(true);  // kill() answered: assume alive
      std::string stat((std::istreambuf_iterator<char>(statFile)),
                       std::istreambuf_iterator<char>());
      // /proc/<pid>/stat is "<pid> (<comm>) <state> ...". comm may itself
      // contain spaces or ')', so the state is found after the LAST ')'.
      size_t rparen = stat.rfind(')');
      if (rparen == std::string::npos || rparen + 2 >= stat.size())
        return Value::makeBool(true);
      if (stat[rparen + 2] == 'Z')
        return Value::makeBool(false);  // dead, awaiting reap
      return Value::makeBool(true);
    }
    std::string name = api.resolveString(args[0]);
    return Value::makeBool(havel::utils::processExistsByName(name));
#else
    return Value::makeBool(false);
#endif
  });

  // ========================================================================
  // process.kill - send signal to PID
  // ========================================================================
  api.registerFunction("__proc.kill", [api](const std::vector<Value>& args) {
    if (args.size() < 2)
      throw std::runtime_error("__proc.kill() requires PID and signal");
    if (!args[0].isInt())
      throw std::runtime_error("__proc.kill() requires a number PID");
    int32_t pid = static_cast<int32_t>(args[0].asInt());
    int signum = -1;
    if (args[1].isInt()) {
      // Raw signum: process.SIGSTOP (19) etc. passed straight through.
      signum = static_cast<int>(args[1].asInt());
    } else {
      std::string sig = api.resolveString(args[1]);
      auto mapped = havel::host::ProcessService::signalFromName(sig);
      if (!mapped)
        throw std::runtime_error("__proc.kill(): unknown signal '" + sig + "'");
      signum = *mapped;
    }
#ifndef _WIN32
    // Guard the three PID values that make kill(2) target havel itself
    // instead of another process:
    //
    //   0  -> the caller's entire process group, havel included
    //   -1 -> every process havel is permitted to signal
    //   getpid() -> havel directly
    //
    // These reached the host function routinely: window.pid() returns 0
    // when there is no active window, so a `!^k` handler that did
    // `process.sendSignal(window.pid(), process.SIGKILL)` killed havel with
    // exit status 137 the moment no window was focused. A typo that made
    // the PID null was harmless (the type check above rejected it), but
    // 0 was a valid integer and went straight to kill(2).
    if (pid <= 0) {
      throw std::runtime_error(
          "__proc.kill(): refusing to signal PID " + std::to_string(pid) +
          " (0 and negative PIDs target process groups, including havel)");
    }
    if (pid == static_cast<int32_t>(getpid())) {
      throw std::runtime_error(
          "__proc.kill(): refusing to signal havel's own PID " +
          std::to_string(pid));
    }
    return Value::makeBool(kill(pid, signum) == 0);
#else
    return Value::makeBool(false);
#endif
  });

  // process.getState - get process state (RUNNING, STOPPED, etc.)
  // ========================================================================
  api.registerFunction("__proc.getState", [api](const std::vector<Value>& args) -> Value {
    if (args.size() < 1)
      throw std::runtime_error("__proc.getState() requires PID");
    if (!args[0].isInt())
      throw std::runtime_error("__proc.getState() requires a number PID");
    int32_t pid = static_cast<int32_t>(args[0].asInt());

#ifndef _WIN32
    std::string statPath = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream statFile(statPath);
    if (!statFile.is_open()) {
      return api.makeString("DEAD");
    }
    std::string line;
    std::getline(statFile, line);
    // /proc/<pid>/stat: "pid (comm) state ppid ...". comm may contain
    // spaces and ')' (e.g. "(Web Content)"), so field positions found by
    // space-splitting are unreliable. The state character is the one right
    // after the LAST ')'. The old space-index arithmetic read the first
    // char of the NEXT field (ppid) instead and returned UNKNOWN for
    // virtually every process.
    size_t closeParen = line.rfind(')');
    if (closeParen != std::string::npos &&
        closeParen + 2 < line.size()) {
      char stateChar = line[closeParen + 2];
      switch (stateChar) {
        case 'R': return api.makeString("RUNNING");
        case 'S': return api.makeString("SLEEPING");
        case 'D': return api.makeString("WAITING");
        case 'Z': return api.makeString("ZOMBIE");
        case 'T':
        case 't': return api.makeString("STOPPED");
        case 'X': return api.makeString("DEAD");
        case 'x': return api.makeString("DEAD");
        case 'K': return api.makeString("WAKEKILL");
        case 'W': return api.makeString("WAKING");
        case 'P': return api.makeString("PARKED");
        case 'I': return api.makeString("IDLE");
        default: return api.makeString("UNKNOWN");
      }
    }
    return api.makeString("UNKNOWN");
#else
    return api.makeString("UNKNOWN");
#endif
  });

  // Signal constants: exposed on the `process` namespace object below (same
  // numbers as modules/std/process.hv; values from <signal.h> so both stay
  // tied to the platform ABI). modules/std/process.hv keeps its own copies
  // for `use { SIGSTOP } from "process"` style imports.
  // ========================================================================

  // ========================================================================
  // process.nice - set nice value for PID
  // ========================================================================
  api.registerFunction("__proc.nice", [](const std::vector<Value>& args) -> Value {
    if (args.size() < 2)
      throw std::runtime_error("__proc.nice() requires PID and nice value");
    if (!args[0].isInt())
      throw std::runtime_error("__proc.nice() requires a number PID");
    if (!args[1].isInt())
      throw std::runtime_error("__proc.nice() requires a number nice value");
    int32_t pid = static_cast<int32_t>(args[0].asInt());
    int64_t niceVal = args[1].asInt();
    if (niceVal < -20 || niceVal > 19)
      throw std::runtime_error("__proc.nice() nice value must be between -20 and 19");
#ifndef _WIN32
    errno = 0;
    int ret = setpriority(PRIO_PROCESS, pid, static_cast<int>(niceVal));
    return Value::makeBool(ret == 0 && errno == 0);
#else
    return Value::makeBool(false);
#endif
  });

  // ========================================================================
  // process.run - run command synchronously, return {pid, exitCode, success, stdout, stderr, error}
  //
  // A string is a shell command line ("cmd arg | other"), an array is an
  // argv vector that is exec'd directly: no word splitting and no globbing,
  // so an argument containing spaces stays one argument. Same contract as
  // the host bridge's process.run and as process.pipe.
  // ========================================================================
  api.registerFunction("__proc.run", [api](const std::vector<Value>& args) {
    if (api.vm().getScheduler())
      api.vm().getScheduler()->yieldCurrentAndCheckTimers();
    if (args.empty())
      throw std::runtime_error("__proc.run() requires a command");

    havel::ProcessResult presult;
    if (args[0].isArrayId()) {
      uint32_t n = api.length(args[0]);
      if (n == 0)
        throw std::runtime_error("__proc.run() requires a non-empty array");
      std::vector<std::string> argv;
      for (uint32_t i = 0; i < n; ++i)
        argv.push_back(procArgString(api, api.getAt(args[0], i)));
      std::vector<std::string> rest(argv.begin() + 1, argv.end());
      havel::LaunchParams params;
      params.method = havel::Method::Sync;
      presult = havel::Launcher::run(argv[0], rest, params);
    } else {
      std::string cmd = api.resolveString(args[0]);
      if (cmd.empty()) {
        auto obj = api.makeObject();
        api.setField(obj, "pid", Value::makeInt(-1));
        api.setField(obj, "exitCode", Value::makeInt(-1));
        api.setField(obj, "success", Value::makeBool(false));
        api.setField(obj, "error", api.makeString("__proc.run() requires a non-empty command"));
        api.setField(obj, "stdout", api.makeString(""));
        api.setField(obj, "stderr", api.makeString(""));
        return obj;
      }
      presult = havel::Launcher::runSync(cmd);
    }

    // success follows the EXIT STATUS, not the spawn: a command that ran
    // and exited non-zero is not a success (modules/std/process.hv's ok(),
    // capture() and runOrThrow() all depend on it).
    const bool ok = presult.error.empty() && presult.exitCode == 0;
    auto obj = api.makeObject();
    api.setField(obj, "pid", Value::makeInt(presult.pid));
    api.setField(obj, "exitCode", Value::makeInt(static_cast<int64_t>(presult.exitCode)));
    api.setField(obj, "success", Value::makeBool(ok));
    api.setField(obj, "error",
                 presult.error.empty() ? Value::makeNull()
                                       : api.makeString(presult.error));
    api.setField(obj, "stdout", api.makeString(presult.out));
    api.setField(obj, "stderr", api.makeString(presult.err));
    return obj;
  });

  // ========================================================================
  // process.pipe - run a command or a pipeline, exec'ing directly (no
  // shell). A flat argv (["ls", "-la"]) is one command; a list of argv
  // arrays ([["grep", "error", "f.txt"], ["wc", "-l"]]) chains each stage's
  // stdout into the next stage's stdin - real pipes, no temp files. The
  // optional second argument is stdin text for the first stage (a string or
  // a prior result object's .stdout). Quoted arguments keep their spaces,
  // which shell-string commands cannot do. Returns the LAST stage's result
  // object; success means exitCode == 0.
  // ========================================================================
  api.registerFunction("__proc.pipe", [api](const std::vector<Value> &args) {
    if (args.empty() || !args[0].isArrayId())
      throw std::runtime_error(
          "__proc.pipe() requires an argv array or a list of argv arrays");

    auto toArgString = [&api](const Value &v) -> std::string {
      return procArgString(api, v);
    };

    std::vector<std::vector<std::string>> stages;
    uint32_t n = api.length(args[0]);
    if (n == 0)
      throw std::runtime_error("__proc.pipe() requires at least one command");

    Value first = api.getAt(args[0], 0);
    if (first.isArrayId()) {
      for (uint32_t i = 0; i < n; ++i) {
        Value stageVal = api.getAt(args[0], i);
        if (!stageVal.isArrayId())
          throw std::runtime_error(
              "__proc.pipe(): every pipeline stage must be an argv array");
        std::vector<std::string> argv;
        uint32_t sn = api.length(stageVal);
        for (uint32_t j = 0; j < sn; ++j)
          argv.push_back(toArgString(api.getAt(stageVal, j)));
        stages.push_back(std::move(argv));
      }
    } else {
      std::vector<std::string> argv;
      for (uint32_t i = 0; i < n; ++i)
        argv.push_back(toArgString(api.getAt(args[0], i)));
      stages.push_back(std::move(argv));
    }

    // Optional stdin for the first stage: text or a prior result's stdout.
    std::string stdinText;
    if (args.size() > 1 && !args[1].isNull()) {
      if (args[1].isObjectId()) {
        Value out = api.getField(args[1], "stdout");
        if (out.isStringId() || out.isStringValId())
          stdinText = api.toString(out);
      } else if (args[1].isStringId() || args[1].isStringValId()) {
        stdinText = api.toString(args[1]);
      }
    }

    int64_t lastPid = -1;
    int32_t lastCode = -1;
    std::string lastStdout, lastStderr, runError;
    for (size_t i = 0; i < stages.size(); ++i) {
      if (stages[i].empty()) {
        runError = "process.pipe(): empty command in pipeline";
        break;
      }
      LaunchParams params;
      params.method = Method::Sync;
      params.input = stdinText;
      std::string exe = stages[i][0];
      std::vector<std::string> rest(stages[i].begin() + 1, stages[i].end());
      auto presult = Launcher::run(exe, rest, params);
      lastPid = presult.pid;
      lastCode = presult.exitCode;
      lastStdout = presult.out;
      lastStderr = presult.err;
      if (!presult.error.empty()) {
        runError = presult.error;
        break;  // spawn failure or timeout: stop the pipeline
      }
      stdinText = presult.out;  // feed the next stage
    }

    auto obj = api.makeObject();
    api.setField(obj, "pid", Value::makeInt(lastPid));
    api.setField(obj, "exitCode", Value::makeInt(static_cast<int64_t>(lastCode)));
    api.setField(obj, "success", Value::makeBool(runError.empty() && lastCode == 0));
    api.setField(obj, "error",
                 runError.empty() ? Value::makeNull() : api.makeString(runError));
    api.setField(obj, "stdout", api.makeString(lastStdout));
    api.setField(obj, "stderr", api.makeString(lastStderr));
    // Same marker the VM uses to stringify process results as their stdout.
    api.setField(obj, "__proc_result", Value::makeBool(true));
    return obj;
  });

  // ========================================================================
  // process.runDetached - run command without waiting, return pid
  //
  // A string is a shell command line, an array is an argv vector that is
  // exec'd directly (same contract as process.run).
  // ========================================================================
  api.registerFunction("__proc.runDetached", [api](const std::vector<Value>& args) {
    if (args.empty())
      throw std::runtime_error("__proc.runDetached() requires a command");

    havel::ProcessResult presult;
    if (args[0].isArrayId()) {
      uint32_t n = api.length(args[0]);
      if (n == 0)
        throw std::runtime_error("__proc.runDetached() requires a non-empty array");
      std::vector<std::string> argv;
      for (uint32_t i = 0; i < n; ++i)
        argv.push_back(procArgString(api, api.getAt(args[0], i)));
      std::vector<std::string> rest(argv.begin() + 1, argv.end());
      presult = havel::Launcher::runDetached(argv[0], rest);
    } else {
      std::string cmd = api.resolveString(args[0]);
      presult = havel::Launcher::runDetached(cmd);
    }
    return Value::makeInt(presult.pid);
  });

  // ========================================================================
  // process.wait - wait for spawned process to finish, update fields on object
  // ========================================================================
  api.registerFunction("__proc.wait", [api](const std::vector<Value>& args) {
    if (api.vm().getScheduler())
      api.vm().getScheduler()->yieldCurrentAndCheckTimers();
    if (args.empty())
      throw std::runtime_error("__proc.wait() requires process object");

    Value procObj = args[0];
    Value pidVal = api.getField(procObj, "pid");
    if (!pidVal.isInt())
      throw std::runtime_error("__proc.wait(): invalid process object");
#ifndef _WIN32
    pid_t pid = static_cast<pid_t>(pidVal.asInt());
    if (pid <= 0)
      throw std::runtime_error("__proc.wait(): process not started");

    // Take the pipe ends out of the map under the lock; the wait itself
    // happens outside the lock because it blocks until the child exits.
    int stdoutFd = -1, stderrFd = -1;
    {
      std::lock_guard<std::mutex> lock(g_spawnMutex);
      auto pit = g_spawnPipes.find(pid);
      if (pit != g_spawnPipes.end()) {
        stdoutFd = pit->second.first;
        stderrFd = pit->second.second;
        g_spawnPipes.erase(pit);
      }
    }

    int exitCode = -1;
    std::string outStr, errStr;
    std::string waitError;
    if (stdoutFd >= 0 || stderrFd >= 0) {
      // Drain the pipes WHILE the child runs. Waiting first deadlocked
      // every child that wrote more than the pipe buffer (64 KiB on Linux):
      // the child blocked in write() while the parent blocked in waitpid().
      auto res = havel::Launcher::waitAndDrain(pid, stdoutFd, stderrFd);
      exitCode = res.exitCode;
      outStr = res.out;
      errStr = res.err;
      waitError = res.error;
    } else {
      // No pipes registered for this pid (not spawned by process.spawn):
      // plain wait, no output to collect.
      int status = 0;
      pid_t ret = waitpid(pid, &status, 0);
      exitCode = (ret > 0 && WIFEXITED(status)) ? WEXITSTATUS(status)
                     : (ret > 0 && WIFSIGNALED(status)) ? -WTERMSIG(status) : -1;
    }

    api.setField(procObj, "exitCode", Value::makeInt(exitCode));
    api.setField(procObj, "success",
                 Value::makeBool(waitError.empty() && exitCode == 0));
    api.setField(procObj, "error",
                 waitError.empty() ? Value::makeNull()
                                   : api.makeString(waitError));
    api.setField(procObj, "stdout", api.makeString(outStr));
    api.setField(procObj, "stderr", api.makeString(errStr));

    return Value::makeInt(exitCode);
#else
    return Value::makeNull();
#endif
  });

  // ========================================================================
  // process.killObj - kill spawned process (use process.kill(pid, sig) for PID)
  // ========================================================================
  api.registerFunction("__proc.killObj", [api](const std::vector<Value>& args) {
    if (args.empty())
      throw std::runtime_error("__proc.killObj() requires process object");

    Value procObj = args[0];
    Value pidVal = api.getField(procObj, "pid");
    if (!pidVal.isInt())
      throw std::runtime_error("__proc.killObj(): invalid process object");

#ifndef _WIN32
    pid_t pid = static_cast<pid_t>(pidVal.asInt());
    if (pid <= 0)
      return Value::makeBool(false);
    // Same self-kill guard as __proc.kill: a process object carrying
    // havel's own PID must not be able to SIGKILL havel.
    if (pid == getpid())
      return Value::makeBool(false);

    // Send SIGKILL directly to ensure process dies
    return Value::makeBool(::kill(pid, SIGKILL) == 0);
#else
    return Value::makeBool(false);
#endif
  });

  // ========================================================================
  // process.spawn - run command, return process object with .pid (data fields only)
  // ========================================================================
  api.registerFunction("__proc.spawn", [api](const std::vector<Value>& args) {
    if (api.vm().getScheduler())
      api.vm().getScheduler()->yieldCurrentAndCheckTimers();
    if (args.empty())
      throw std::runtime_error("__proc.spawn() requires a command");
    std::string cmd = api.resolveString(args[0]);
#ifndef _WIN32
    int stdout_pipe[2], stderr_pipe[2];
    if (pipe(stdout_pipe) < 0 || pipe(stderr_pipe) < 0)
      throw std::runtime_error("__proc.spawn() pipe failed");

    // posix_spawn instead of fork(): fork() in this heavily multithreaded
    // process (VM thread, executor workers, timers, input threads) is unsafe
    // (child can inherit held mutexes and deadlock before execl) and the
    // child inherited havel's process group, so any group-directed SIGTERM
    // (shell `kill 0`, `timeout` wrappers, script traps) killed the whole
    // havel process "randomly". posix_spawn + POSIX_SPAWN_SETSID gives the
    // child its own session: stray signals no longer reach us.
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    // The child gets EOF on stdin instead of inheriting havel's stdin: a
    // spawned helper must not compete with the script for terminal input.
    // Same contract as the synchronous run paths, which close stdin.
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                     O_RDONLY, 0);
    posix_spawn_file_actions_addclose(&actions, stdout_pipe[0]);
    posix_spawn_file_actions_addclose(&actions, stderr_pipe[0]);
    posix_spawn_file_actions_adddup2(&actions, stdout_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, stderr_pipe[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, stdout_pipe[1]);
    posix_spawn_file_actions_addclose(&actions, stderr_pipe[1]);

    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t emptyMask;
    sigemptyset(&emptyMask);
    (void)posix_spawnattr_setsigmask(&attr, &emptyMask);
    (void)posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK |
                                             POSIX_SPAWN_SETSID);
    // Reset signal dispositions in the child so an inherited handler
    // (e.g. our fatal-signal handler) cannot fire there.
    (void)posix_spawnattr_setpgroup(&attr, 0);

    std::vector<char*> argv;
    argv.push_back(const_cast<char*>("sh"));
    argv.push_back(const_cast<char*>("-c"));
    argv.push_back(const_cast<char*>(cmd.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    int spawn_rc = posix_spawnp(&pid, "/bin/sh", &actions, &attr,
                                argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    if (spawn_rc != 0) {
      close(stdout_pipe[0]); close(stdout_pipe[1]);
      close(stderr_pipe[0]); close(stderr_pipe[1]);
      throw std::runtime_error("__proc.spawn() posix_spawn failed: " +
                               std::string(strerror(spawn_rc)));
    }

    close(stdout_pipe[1]);
    close(stderr_pipe[1]);

    {
      std::lock_guard<std::mutex> lock(g_spawnMutex);
      g_spawnPipes[pid] = {stdout_pipe[0], stderr_pipe[0]};
    }

    auto obj = api.makeObject();
    api.setField(obj, "pid", Value::makeInt(pid));
#else
    auto obj = api.makeObject();
    api.setField(obj, "pid", Value::makeInt(-1));
#endif
    return obj;
  });

  // ========================================================================
  // system namespace object
  // ========================================================================
  auto systemObj = api.makeObject();
  api.setField(systemObj, "detect", api.makeFunctionRef("system.detect"));
  api.setField(systemObj, "hardware", api.makeFunctionRef("system.hardware"));
  // MERGE into the live `system` object; never fork a second one.
  //
  // By the time this runs, VM::registerDefaultHostGlobals has already
  // installed a `system` object (it carries gc/gcStats - system.detect was
  // not registered yet, so that object has no detect/hardware), and
  // VM::loadModule has snapshotted it into baseModuleGlobals_. Replacing
  // the global here created a SECOND object: the script's top level
  // resolved the new one, a module context kept resolving the snapshot, and
  // the snapshot never received detect/hardware. `system.detect()` called
  // from inside a module function therefore returned null - the whole
  // `wm: null` class of failure (start.hv's `sys.windowManager.lower()`).
  //
  // findGlobalValueByName resolves across the full scope chain, so it finds
  // the object wherever it is currently bound, not just the ambient map.
  Value existingSystem;
  if (api.vm().findGlobalValueByName("system", &existingSystem) &&
      existingSystem.isObjectId()) {
    if (!api.hasField(existingSystem, "detect"))
      api.setField(existingSystem, "detect", api.makeFunctionRef("system.detect"));
    if (!api.hasField(existingSystem, "hardware"))
      api.setField(existingSystem, "hardware",
                   api.makeFunctionRef("system.hardware"));
    api.setGlobal("system", existingSystem);
  } else {
    api.setGlobal("system", systemObj);
  }

  // ========================================================================
  // process namespace object
  // ========================================================================
  auto processObj = api.makeObject();
  api.setField(processObj, "find", api.makeFunctionRef("__proc.find"));
  api.setField(processObj, "exists", api.makeFunctionRef("__proc.exists"));
  api.setField(processObj, "kill", api.makeFunctionRef("__proc.kill"));
  api.setField(processObj, "nice", api.makeFunctionRef("__proc.nice"));
  api.setField(processObj, "run", api.makeFunctionRef("__proc.run"));
  api.setField(processObj, "pipe", api.makeFunctionRef("__proc.pipe"));
  api.setField(processObj, "runDetached", api.makeFunctionRef("__proc.runDetached"));
  api.setField(processObj, "spawn", api.makeFunctionRef("__proc.spawn"));
  api.setField(processObj, "wait", api.makeFunctionRef("__proc.wait"));
    api.setField(processObj, "killObj", api.makeFunctionRef("__proc.killObj"));
    api.setField(processObj, "exit", api.makeFunctionRef("sys.exit"));
    api.setField(processObj, "pid", api.makeFunctionRef("__proc.pid"));
    api.setField(processObj, "ppid", api.makeFunctionRef("__proc.ppid"));
    // State query + generic signal entry point. sendSignal aliases __proc.kill
    // (same contract as modules/std/process.hv's sendSignal): both take a
    // PID and a signal name or raw signum.
    api.setField(processObj, "getState", api.makeFunctionRef("__proc.getState"));
    api.setField(processObj, "sendSignal", api.makeFunctionRef("__proc.kill"));
#ifndef _WIN32
    api.setField(processObj, "SIGKILL", Value::makeInt(SIGKILL));
    api.setField(processObj, "SIGTERM", Value::makeInt(SIGTERM));
    api.setField(processObj, "SIGHUP", Value::makeInt(SIGHUP));
    api.setField(processObj, "SIGINT", Value::makeInt(SIGINT));
    api.setField(processObj, "SIGSTOP", Value::makeInt(SIGSTOP));
    api.setField(processObj, "SIGCONT", Value::makeInt(SIGCONT));
#else
    api.setField(processObj, "SIGKILL", Value::makeInt(9));
    api.setField(processObj, "SIGTERM", Value::makeInt(15));
    api.setField(processObj, "SIGHUP", Value::makeInt(1));
    api.setField(processObj, "SIGINT", Value::makeInt(2));
    api.setField(processObj, "SIGSTOP", Value::makeInt(19));
    api.setField(processObj, "SIGCONT", Value::makeInt(18));
#endif
    api.setGlobal("process", processObj);
}

} // namespace havel::stdlib

#ifdef HAVEL_MODULE_PLUGIN
#include "c/ModulePlugin.h"

HAVEL_MODULE_PLUGIN_EAGER_A3(sys, "1.0.0", "System operations stdlib module", "system", "process", "jit",
havel::stdlib::registerSysModule(*api);
)
#endif
