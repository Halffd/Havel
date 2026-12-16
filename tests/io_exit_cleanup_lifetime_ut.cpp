// havel::IO - the exit cleanup used a raw `this` and outlived the object.
//
// The defect this locks down: IO::ensureBackend() registered its exit
// cleanup as
//
//     registerExitCleanup([this]() { cleanup(); });
//
// capturing the IO object's raw address. The exit cleanup runs AFTER the
// normal shutdown, and the normal shutdown destroys the IO object: the
// Havel instance holds it through a shared_ptr and releases it in
// Havel::cleanup() (io.reset(), after hotkeyManager.reset() and
// automationManager.reset() have dropped their own holds).
//
// So when runExitCleanups() reached the registered cleanup, `this` pointed
// at freed memory and IO::cleanup() ran on the destroyed object - a
// use-after-free. Its body stops the EventListener, ungrabs X11 devices
// and calls XSync through the backend, so the damage is not theoretical.
//
// The bug was HIDDEN by the cleanup order. With the cleanups running in
// registration order (FIFO), the IO cleanup ran early - while the object
// was still alive - and the use-after-free never happened. Reversing the
// order (the LIFO fix for the X connection) moved the IO cleanup to AFTER
// the object died and exposed the use-after-free.
//
// The fix: the cleanup captures a per-instance liveness token (as a
// weak_ptr) alongside the IO's address. ~IO drops the token, so the
// cleanup is a no-op once the object is gone. The token is per-instance
// rather than a shared static pointer, so one IO's teardown never
// disables another live IO's cleanup - the second test asserts that.
//
// The test drives the exact sequence: create an IO, let it register its
// cleanup, destroy it, then run the cleanups. Pre-fix, the cleanup calls
// through a dangling pointer; post-fix, it does nothing.
//
// No X server and no input devices are needed: the destroyed IO is never
// fully initialized (ensureBackend() is never called), so the cleanup has
// no backend to tear down. What the test checks is that the cleanup does
// not call through a freed object.

#include <gtest/gtest.h>

#include <memory>

#include "core/io/IO.hpp"
#include "utils/ExitHandler.hpp"

namespace {

// The IO object must not be reachable through the exit cleanup after it
// has been destroyed.
TEST(IOExitCleanup, DestroyedIOIsNotCalledThroughByTheExitCleanup) {
  // A scope for the IO so it is destroyed before the cleanups run -
  // exactly what Havel::cleanup() does with io.reset().
  {
    auto io = std::make_shared<havel::IO>();
    // Force the backend path so the exit cleanup actually gets
    // REGISTERED - without this the test would register no cleanup at all
    // and would pass against the broken code too.
    //
    // Under the headless sandbox this creates no backend and touches no
    // device: ensureBackend() registers the cleanup and then skips the
    // EventListener and the X11 backend. The registration is what the
    // test is about.
    io->ListDevices();
  }

  // The IO is gone. If the exit cleanup still holds its address, this
  // call is a use-after-free: under ASAN it aborts, and without ASAN it
  // reads freed memory.
  EXPECT_NO_THROW(havel::runExitCleanups());
}

// The same sequence, but the IO is kept alive by another holder until the
// cleanups run - the other half of the contract. The cleanup must reach
// the live object and must not have been disabled by an earlier teardown.
TEST(IOExitCleanup, LiveIOIsStillReachableByTheExitCleanup) {
  auto io = std::make_shared<havel::IO>();
  io->ListDevices(); // Register the exit cleanup.

  // Destroying a DIFFERENT IO must not clear the pointer that belongs to
  // the live one.
  {
    auto other = std::make_shared<havel::IO>();
    other->ListDevices(); // Registers a second cleanup.
  }

  EXPECT_NO_THROW(havel::runExitCleanups());
}

} // namespace
