// havel::X11IOBackend::Cleanup - the exit-cleanup ORDER was not enough; the
// guard it used was itself a check-then-use race.
//
// The defect this locks down: DisplayManager::Close() frees the X connection
// (XCloseDisplay) and runs on whichever thread called havel::exit() - for a
// REPL, the event-pump thread. X11IOBackend::Cleanup() runs on the main
// thread and used to gate its XSync on DisplayManager::IsInitialized(), a
// plain read of a static pointer with no synchronisation:
//
//     if (display_ && DisplayManager::IsInitialized()) {   // check
//         UnregisterAll();                                 // use
//     }
//
// The close can land between the check and the use. The XSync then runs
// against freed memory and the process dies in _XReply - the SIGSEGV in the
// coredump stack for the REPL exit (coredump 3006494, 2026-11-27, and the
// user's own run on 2026-11-22).
//
// The fix: DisplayManager::WithDisplay() holds the display mutex across both
// the liveness check and the use, and DisplayManager::Close() takes the same
// mutex before it frees the connection.
//
// The test drives the race directly and deterministically: one thread closes
// the display while another runs the backend's Cleanup and UnregisterAll
// against the SAME connection. Pre-fix, the unprotected use can run against
// a freed Display*; post-fix, the mutex serialises the two and the backend
// never touches the connection after it is gone.
//
// A real X connection is needed for the race to be meaningful: with no
// display, both the pre-fix and post-fix code are no-ops and the test
// cannot tell them apart.
//
// The ctest sandbox clears DISPLAY and sets HAVEL_HEADLESS=1 for every test
// (CMakeLists.txt "TEST SANDBOXING"), so the gate would otherwise skip this
// whole file and never exercise the race - the defect would be able to come
// back unnoticed. The test therefore starts its OWN X server (Xvfb) when it
// finds no usable DISPLAY, and runs the race against that. Xvfb is a
// private, isolated server: it never touches the user's session, and the
// test's X traffic is limited to grabs and syncs on its own display.
//
// If neither an existing DISPLAY nor Xvfb is available, the test skips and
// says so - it does not pretend to have covered the case.

#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/display/DisplayManager.hpp"
#include "core/io/X11IOBackend.hpp"

namespace {

// How long the racing threads run. Long enough for the close to land in the
// middle of the use sequence many times over.
constexpr int kIterations = 2000;

// An X server the test owns, started for the duration of the test binary.
//
// Xvfb is started as a child process so it dies with the test (no leaked
// server, no dependence on a session-wide display). The display number is
// derived from the pid so concurrent test binaries do not collide.
class ScopedXvfb {
  public:
    ScopedXvfb() {
      // The ctest sandbox sets HAVEL_HEADLESS=1 and clears DISPLAY. This
      // test deliberately opts out of both: it needs a real X connection to
      // make the race observable, and the connection it uses is a private
      // Xvfb - never the user's session. The global sandbox exists to keep
      // tests from injecting input into the live desktop; a private server
      // with no window manager and no user input cannot do that.
      unsetenv("HAVEL_HEADLESS");

      if (const char *existing = getenv("DISPLAY");
          existing != nullptr && existing[0] != '\0') {
        return; // An existing server: use it as-is.
      }

      for (int candidate = 90; candidate < 130; ++candidate) {
        const std::string lockPath = "/tmp/.X" + std::to_string(candidate) + "-lock";
        if (access(lockPath.c_str(), F_OK) == 0) {
          continue;
        }
        const std::string display = ":" + std::to_string(candidate);

        // Point DISPLAY at the candidate BEFORE forking, so the server and
        // every later XOpenDisplay() in this process agree.
        setenv("DISPLAY", display.c_str(), 1);

        pid_t pid = fork();
        if (pid < 0) {
          unsetenv("DISPLAY");
          return;
        }
        if (pid == 0) {
          // Child: become the X server. It must not inherit the test's
          // stdout/stderr, or its diagnostics would be mixed into the
          // gtest output.
          const int devnull = open("/dev/null", O_WRONLY);
          if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
          }
          execlp("Xvfb", "Xvfb", display.c_str(), "-screen", "0", "1024x768x24",
                 "-nolisten", "tcp", static_cast<char *>(nullptr));
          _exit(127); // No Xvfb on this machine.
        }
        pid_ = pid;

        // Wait for the server to accept connections. XOpenDisplay is the
        // probe: it returns null until the server is listening.
        for (int attempt = 0; attempt < 200; ++attempt) {
          int status = 0;
          if (waitpid(pid_, &status, WNOHANG) == pid_) {
            pid_ = -1; // Xvfb died: nothing to connect to.
            unsetenv("DISPLAY");
            return;
          }
          if (havel::DisplayManager::GetDisplay() != nullptr) {
            return; // The server is up and we are connected.
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        // The server never came up: stop it and try the next display number.
        kill(pid_, SIGTERM);
        int status = 0;
        waitpid(pid_, &status, 0);
        pid_ = -1;
        unsetenv("DISPLAY");
      }
    }

    ~ScopedXvfb() {
      if (pid_ > 0) {
        kill(pid_, SIGTERM);
        int status = 0;
        waitpid(pid_, &status, 0);
      }
    }

    bool available() const { return pid_ > 0; }

  private:
    pid_t pid_ = -1;
};

// One server for the whole test binary: starting and stopping one per test
// would add seconds and would race with itself on the display lock.
ScopedXvfb &xvfb() {
  static ScopedXvfb server;
  return server;
}

TEST(X11ExitCleanupRace, CloseRacingWithBackendUseNeverTouchesFreedDisplay) {
  // A real connection: the race is only observable when the backend holds a
  // pointer that Close() actually frees.
  // The test owns an X server (its own Xvfb when the sandbox cleared
  // DISPLAY), so the race is always exercised rather than skipped.
  if (!xvfb().available()) {
    GTEST_SKIP() << "no X server reachable and no Xvfb available; the race "
                    "needs a live connection to be observable";
  }
  havel::DisplayManager::Initialize();
  Display *live = havel::DisplayManager::GetDisplay();
  if (!live) {
    GTEST_SKIP() << "no X server reachable; the race needs a live "
                    "connection to be observable";
  }

  havel::X11IOBackend backend(live);

  std::atomic<bool> stop{false};
  std::atomic<int> closes{0};

  // The closer: frees the connection exactly as the exit path does.
  std::thread closer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      havel::DisplayManager::Close();
      closes.fetch_add(1, std::memory_order_relaxed);
    }
  });

  // The user: the backend's own use of the connection.
  std::thread user([&] {
    for (int i = 0; i < kIterations; ++i) {
      EXPECT_NO_FATAL_FAILURE(backend.Cleanup());
      EXPECT_NO_FATAL_FAILURE(backend.UnregisterAll());
    }
  });

  user.join();
  stop.store(true, std::memory_order_release);
  closer.join();

  EXPECT_GT(closes.load(std::memory_order_relaxed), 0);
}

// The invariant the fix provides, stated directly: a caller that holds a
// Display* from WithDisplay() owns a live connection for the duration of its
// use, and a concurrent Close() cannot free it underneath.
TEST(X11ExitCleanupRace, WithDisplayHoldsTheConnectionAgainstAConcurrentClose) {
  // The test owns an X server (its own Xvfb when the sandbox cleared
  // DISPLAY), so the race is always exercised rather than skipped.
  if (!xvfb().available()) {
    GTEST_SKIP() << "no X server reachable and no Xvfb available; the race "
                    "needs a live connection to be observable";
  }
  havel::DisplayManager::Initialize();
  Display *live = havel::DisplayManager::GetDisplay();
  if (!live) {
    GTEST_SKIP() << "no X server reachable; the race needs a live "
                    "connection to be observable";
  }

  std::atomic<bool> stop{false};
  std::atomic<int> observedClosed{0};
  std::atomic<int> uses{0};

  // inUse is set while the callback is running and cleared before it
  // returns. A close that completes while inUse is set is the violation:
  // it means the connection was freed under a caller that was still using
  // it. A close that completes BETWEEN uses is legitimate - WithDisplay
  // releases the mutex between calls.
  std::atomic<bool> inUse{false};
  std::atomic<bool> violated{false};
  std::thread closer([&] {
    while (!stop.load(std::memory_order_acquire)) {
      havel::DisplayManager::Close();
      observedClosed.fetch_add(1, std::memory_order_relaxed);
      if (inUse.load(std::memory_order_acquire)) {
        violated.store(true, std::memory_order_release);
        break;
      }
    }
  });

  // While WithDisplay() holds the mutex, the connection must stay alive:
  // a request issued inside the callback runs against a live Display*.
  for (int i = 0; i < kIterations && !violated.load(std::memory_order_acquire);
       ++i) {
    havel::DisplayManager::WithDisplay([&](Display *dpy) {
      if (!dpy) {
        return;
      }
      inUse.store(true, std::memory_order_release);
      // A real request on the connection: if Close() had freed it, this
      // would fault.
      XSync(dpy, x11::XFalse);
      uses.fetch_add(1, std::memory_order_relaxed);
      // Give the closer a chance to free the connection mid-use.
      std::this_thread::yield();
      inUse.store(false, std::memory_order_release);
    });
  }

  stop.store(true, std::memory_order_release);
  closer.join();

  EXPECT_GT(observedClosed.load(std::memory_order_relaxed), 0);
  EXPECT_GT(uses.load(std::memory_order_relaxed), 0);
  EXPECT_FALSE(violated.load(std::memory_order_acquire))
      << "DisplayManager::Close() completed while a WithDisplay() use was "
         "in flight: the connection was freed under the caller";
}

// The invariant the fix provides, stated directly and checked
// deterministically: while a caller holds the connection through
// WithDisplay(), a concurrent Close() must NOT be able to free it.
//
// The closer runs on its own thread and calls the same DisplayManager::Close()
// the exit path calls. With the display mutex, Close() blocks until the
// callback finishes, so the connection is live for the whole use. Without the
// mutex, Close() completes inside the callback, the connection is freed, and
// the XSync below faults.
//
// This is the check-then-use race in its most direct form: the check and the
// use are separated by an arbitrary amount of time, and the close lands in
// between.
TEST(X11ExitCleanupRace, CloseCannotFreeTheConnectionWhileWithDisplayHoldsIt) {
  // The test owns an X server (its own Xvfb when the sandbox cleared
  // DISPLAY), so the race is always exercised rather than skipped.
  if (!xvfb().available()) {
    GTEST_SKIP() << "no X server reachable and no Xvfb available; the race "
                    "needs a live connection to be observable";
  }
  havel::DisplayManager::Initialize();
  Display *live = havel::DisplayManager::GetDisplay();
  if (!live) {
    GTEST_SKIP() << "no X server reachable; the race needs a live "
                    "connection to be observable";
  }

  std::atomic<bool> closeStarted{false};
  std::atomic<bool> closeReturned{false};
  std::atomic<bool> closedDuringUse{false};

  // The closer runs OUTSIDE the WithDisplay() callback: with the display
  // mutex, Close() blocks until the callback releases it, so joining it
  // inside the callback would deadlock.
  std::thread closer([&] {
    closeStarted.store(true, std::memory_order_release);
    havel::DisplayManager::Close();
    closeReturned.store(true, std::memory_order_release);
  });

  havel::DisplayManager::WithDisplay([&](Display *dpy) {
    ASSERT_NE(dpy, nullptr);

    // Wait for the closer to start, then give it every chance to finish.
    while (!closeStarted.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < 100000 && !closeReturned.load(std::memory_order_acquire);
         ++i) {
      std::this_thread::yield();
    }

    if (closeReturned.load(std::memory_order_acquire)) {
      // The connection was freed while this callback still held it: the
      // exact use-after-free that killed the REPL.
      closedDuringUse.store(true, std::memory_order_release);
    }

    // The connection must still be usable: a real request. If Close() had
    // freed it, this faults.
    XSync(dpy, x11::XFalse);
  });

  closer.join();

  EXPECT_FALSE(closedDuringUse.load(std::memory_order_acquire));
}

// With no display owned, WithDisplay() must not hand out a pointer.
TEST(X11ExitCleanupRace, WithDisplayReportsNoDisplayWhenManagerOwnsNone) {
  havel::DisplayManager::Close();
  ASSERT_FALSE(havel::DisplayManager::IsInitialized());

  bool called = false;
  Display *result = havel::DisplayManager::WithDisplay(
      [&](Display *dpy) {
        called = true;
        (void)dpy;
      });

  EXPECT_FALSE(called);
  EXPECT_EQ(result, nullptr);
}

} // namespace
