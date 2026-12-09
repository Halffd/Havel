// havel::runExitCleanups - the cleanup ORDER was the defect, not the guards.
//
// The defect this locks down: runExitCleanups() ran the registered cleanups
// in REGISTRATION order (FIFO). The exit path registers the owners of a
// shared resource first and the users of that resource later:
//
//   DisplayManager::Initialize()  -> registers Close()   (owns the X conn)
//   IO::ensureBackend()           -> registers cleanup()  (uses the X conn)
//
// FIFO therefore freed the X connection while IO::cleanup() still held a
// Display* and still intended to issue X requests. The process then died in
// _XReply:
//
//   runExitCleanups -> IO::cleanup -> X11IOBackend::Cleanup
//                    -> XSync -> _XReply   (SIGSEGV)
//
// That is the stack in the user's REPL coredump (2026-11-22) and in
// coredump 3006494 (2026-11-27). The order guard that shipped with it
// (IsInitialized()) only narrowed the window: it made the backend skip X
// traffic once the display was gone, so the crash became rarer - but it
// also meant the backend's cleanup did NO work at all on the normal path.
//
// The fix: runExitCleanups() runs the cleanups in REVERSE registration order
// (LIFO). The users of a resource unwind first, while the resource is
// still alive; the owner frees it last.
//
// The test states the ordering rule directly, without needing an X server:
// a cleanup registered later must run before a cleanup registered earlier.
// It is the same rule the X crash depended on, expressed so it can be
// checked on every machine.

#include <gtest/gtest.h>

#include <algorithm>
#include <stdexcept>
#include <vector>

#include "utils/ExitHandler.hpp"

namespace {

// The order the cleanups ran in, recorded by index.
std::vector<int> &orderLog() {
  static std::vector<int> log;
  return log;
}

// Register a cleanup that records its index when it runs.
void recordOrder(int index) {
  havel::registerExitCleanup([index]() { orderLog().push_back(index); });
}

} // namespace

TEST(ExitCleanupOrder, LaterCleanupRunsBeforeEarlierOne) {
  orderLog().clear();

  // Registered in this order: the "owner" first, the "user" second - the
  // same shape as DisplayManager::Close() before IO::cleanup().
  recordOrder(0); // owner
  recordOrder(1); // user
  recordOrder(2); // another user

  havel::runExitCleanups();

  ASSERT_EQ(orderLog().size(), 3u);
  // LIFO: the last registered runs first.
  EXPECT_EQ(orderLog()[0], 2);
  EXPECT_EQ(orderLog()[1], 1);
  EXPECT_EQ(orderLog()[2], 0);
}

TEST(ExitCleanupOrder, EveryCleanupRunsExactlyOnce) {
  orderLog().clear();

  recordOrder(0);
  recordOrder(1);
  recordOrder(2);

  havel::runExitCleanups();

  ASSERT_EQ(orderLog().size(), 3u);
  // No duplicates, no losses.
  EXPECT_EQ(std::count(orderLog().begin(), orderLog().end(), 0), 1);
  EXPECT_EQ(std::count(orderLog().begin(), orderLog().end(), 1), 1);
  EXPECT_EQ(std::count(orderLog().begin(), orderLog().end(), 2), 1);
}

TEST(ExitCleanupOrder, RunningTheCleanupsTwiceDoesNotRepeatThem) {
  orderLog().clear();

  recordOrder(0);
  recordOrder(1);

  havel::runExitCleanups();
  ASSERT_EQ(orderLog().size(), 2u);

  // Both paths in the tree run the cleanups: havel::exit() runs them, and
  // main() runs them again after launcher.run() returns. The second run
  // must not repeat the teardown - a repeated DisplayManager::Close() or
  // IO::cleanup() reaches into resources the first run already released.
  havel::runExitCleanups();

  EXPECT_EQ(orderLog().size(), 2u)
      << "the cleanup list was not drained: a second run repeated the "
         "teardown";
}

TEST(ExitCleanupOrder, AThrowingCleanupDoesNotStopTheOthers) {
  orderLog().clear();

  // A cleanup that throws must not prevent the ones after it from
  // running: a failed teardown of one subsystem must not leave another
  // subsystem's resources alive (that is how a half-torn-down process
  // reaches static destruction with dangling references).
  havel::registerExitCleanup([]() { throw std::runtime_error("boom"); });
  recordOrder(1);
  havel::registerExitCleanup([]() { throw std::runtime_error("boom again"); });
  recordOrder(3);

  EXPECT_NO_THROW(havel::runExitCleanups());

  // The throwing cleanups are skipped, the surviving ones still run.
  EXPECT_EQ(std::count(orderLog().begin(), orderLog().end(), 1), 1);
  EXPECT_EQ(std::count(orderLog().begin(), orderLog().end(), 3), 1);
}
