#include "ExitHandler.hpp"
#include "Logger.hpp"
#include <atomic>
#include <cstdlib>
#include <unistd.h>
#include <cstring>
#include <vector>
#include <utility>

namespace havel {

void EmergencyUngrabAllEvdevSignalSafe();
void EmergencyUngrabAllX11SignalSafe();

static std::atomic<bool> g_exiting{false};
static std::function<void()> g_cleanup_fn;
static std::vector<std::function<void()>> g_exit_cleanups;

void registerExitCleanup(std::function<void()> fn) {
  g_exit_cleanups.push_back(std::move(fn));
}

void runExitCleanups() {
  // Reverse registration order (LIFO), not registration order (FIFO).
  //
  // A cleanup registered later depends on resources owned by an earlier one,
  // so the later one must be torn down FIRST. The exit path registers
  // DisplayManager::Close() early (it opens the X connection) and the
  // X-using subsystems later (IO::cleanup, the X11 adapter's ungrab, the
  // window backend). Running them in registration order therefore freed the
  // X connection while the subsystems still held a Display* and still
  // intended to issue X requests - the process then died in _XReply:
  //
  //   runExitCleanups -> IO::cleanup -> X11IOBackend::Cleanup
  //                    -> XSync -> _XReply   (SIGSEGV)
  //
  // LIFO makes the X-using subsystems unwind first, while the connection
  // they need is still alive, and DisplayManager::Close() - which frees it
  // - runs last.
  //
  // The reverse order is also the natural ownership order: a subsystem
  // registers its cleanup when it acquires the resource it needs, and
  // releases it when it goes away.
  //
  // The list is moved out before running, so a cleanup that registers
  // another cleanup cannot make this loop re-run the ones already done,
  // and a second call to runExitCleanups() does not repeat the teardown.
  // Both paths exist in the tree: havel::exit() runs the cleanups, and
  // main() runs them again after launcher.run() returns.
  auto cleanups = std::move(g_exit_cleanups);
  g_exit_cleanups.clear();

  for (auto it = cleanups.rbegin(); it != cleanups.rend(); ++it) {
    try {
      (*it)();
    } catch (...) {
      // Ignore exceptions in cleanup
    }
  }
}

bool isExiting() { return g_exiting.load(std::memory_order_acquire); }

static const char *reasonStr(ExitReason r) {
  switch (r) {
  case ExitReason::Normal:      return "normal";
  case ExitReason::SignalInt:   return "SIGINT";
  case ExitReason::SignalTerm:  return "SIGTERM";
  case ExitReason::SignalQuit:  return "SIGQUIT";
  case ExitReason::SignalHup:   return "SIGHUP";
  case ExitReason::SignalCrash: return "crash";
  case ExitReason::Exception:   return "exception";
  case ExitReason::Forced:      return "forced";
  case ExitReason::VmExit:      return "vm_exit";
  }
  return "?";
}

static bool isSignalContext(ExitReason reason) {
  return reason == ExitReason::SignalInt ||
         reason == ExitReason::SignalTerm ||
         reason == ExitReason::SignalQuit ||
         reason == ExitReason::SignalHup ||
         reason == ExitReason::SignalCrash;
}

static void writeStderr(const char *msg) {
  auto len = strlen(msg);
  ssize_t unused = write(STDERR_FILENO, msg, len);
  (void)unused;
}

[[noreturn]] void exit(ExitReason reason, int code) {
  if (g_exiting.exchange(true)) {
    // Re-entrancy: already exiting. Terminate immediately.
    _exit(code);
  }

  if (isSignalContext(reason)) {
    writeStderr("havel::exit reason=");
    writeStderr(reasonStr(reason));
    writeStderr("\n");
    EmergencyUngrabAllEvdevSignalSafe();
    EmergencyUngrabAllX11SignalSafe();
    _exit(code);
  }

  info("havel::exit reason={} code={}", reasonStr(reason), code);

  EmergencyUngrabAllEvdevSignalSafe();
  EmergencyUngrabAllX11SignalSafe();

  if (g_cleanup_fn) {
    g_cleanup_fn();
  }

  // Run all registered exit cleanups
  runExitCleanups();

  std::exit(code);
}

} // namespace havel
