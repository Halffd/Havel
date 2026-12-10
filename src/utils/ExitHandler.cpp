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
  // LIFO, and move the list out first so the teardown is idempotent
  // (havel::exit() and main() can both call this; a stack Havel's
  // destructor may also have run cleanup() before main() gets here).
  // Order is load-bearing: registration is NOT ownership order. The X
  // connection's OWNER (DisplayManager::Close, registered during
  // Initialize) is registered BEFORE its USERS (IO::cleanup ->
  // X11IOBackend::Cleanup, which still issues XSync on the Display*).
  // FIFO freed the connection while IO::cleanup still held a Display*,
  // producing the REPL-exit SIGSEGV (coredump 3006494: PumpOnce ->
  // havel::exit -> runExitCleanups -> IO::cleanup -> XSync -> _XReply).
  // Reversed order runs users before the owner. Same fix as
  // havel-3 37d628276c.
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
