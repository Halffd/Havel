// evdev hotplug retry/reattach - the "unplug/replug stops hotkeys" fix.
//
// Defect 1: a FAILED capability query (device still initializing, or
// ENODEV/EIO under IO stall) produced capabilities == 0, and AttachDevice
// then put the device name in ignoredNames_ PERMANENTLY. A failed name
// ioctl made that name "Unknown", which poisoned every later device whose
// name also failed to read. One bad read and hotkeys never came back.
//
// Defect 2: an already-tracked path was skipped as "already tracked" even
// when its fd was dead (unplug without a node delete), so re-attachment
// never happened.
//
// These tests drive the real AttachDevice path with an injected
// capability answer (InputBackend::SetCapabilityQueryHookForTest) and a
// real file (/dev/null: open() succeeds, evdev ioctls fail), so no
// hardware, no /dev/uinput, no root is needed.
//
// Mutation check: restoring the old "blacklist on unknown caps" behavior
// fails FailedQueryDoesNotPoisonRetry (second attach never happens);
// restoring "skip already tracked" fails DeadEntryReattaches.

#include <gtest/gtest.h>

#include <string>

#include "core/io/EvdevAdapter.hpp"
#include "core/io/InputBackend.hpp"

namespace {

using havel::InputBackend;

// CAP_KEYBOARD from EvdevAdapter.cpp's capability flags.
constexpr uint32_t kCapsKeyboard = 1;

struct Adapter {
    std::unique_ptr<InputBackend> backend = havel::CreateEvdevAdapter();
    ~Adapter() { backend->Shutdown(); }
};

TEST(EvdevHotplug, FailedQueryDoesNotPoisonRetry) {
    Adapter a;
    // First answer: capability query FAILED (unknown), no capabilities.
    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) { return InputBackend::CapabilityAnswer{0, false}; });
    EXPECT_FALSE(a.backend->AttachDevice("/dev/null"));
    // The failed query must NOT blacklist anything - especially not the
    // "Unknown" name a failed EVIOCGNAME produces.
    EXPECT_FALSE(a.backend->IsDeviceIgnoredForTest("Unknown"));
    EXPECT_EQ(a.backend->GetDeviceCount(), 0u);

    // Second answer: the device is ready and is a keyboard. The retry must
    // succeed; before the fix it was rejected by the stale blacklist.
    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) {
            return InputBackend::CapabilityAnswer{kCapsKeyboard, true};
        });
    EXPECT_TRUE(a.backend->AttachDevice("/dev/null"));
    EXPECT_EQ(a.backend->GetDeviceCount(), 1u);
}

TEST(EvdevHotplug, PositiveNonInputNeverBlacklistsUnknownName) {
    Adapter a;
    // Positively determined non-input device, but its name could not be
    // read ("Unknown"): the blacklist must not learn that name, or every
    // later device with a failed name read would be rejected too.
    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) { return InputBackend::CapabilityAnswer{0, true}; });
    EXPECT_FALSE(a.backend->AttachDevice("/dev/null"));
    EXPECT_FALSE(a.backend->IsDeviceIgnoredForTest("Unknown"));

    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) {
            return InputBackend::CapabilityAnswer{kCapsKeyboard, true};
        });
    EXPECT_TRUE(a.backend->AttachDevice("/dev/null"));
}

TEST(EvdevHotplug, DeadEntryReattaches) {
    Adapter a;
    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) {
            return InputBackend::CapabilityAnswer{kCapsKeyboard, true};
        });
    ASSERT_TRUE(a.backend->AttachDevice("/dev/null"));
    ASSERT_EQ(a.backend->GetDeviceCount(), 1u);

    // Simulate an unplug whose node was never deleted: the entry is still
    // tracked but its fd is dead. Re-attachment must replace the dead
    // entry, not skip it as "already tracked".
    a.backend->MarkDeviceDeadForTest("/dev/null");
    EXPECT_TRUE(a.backend->AttachDevice("/dev/null"));
    EXPECT_EQ(a.backend->GetDeviceCount(), 1u);
}

TEST(EvdevHotplug, FailedStartupGrabIsRetried) {
    Adapter a;
    a.backend->SetCapabilityQueryHookForTest(
        [](const std::string &) {
            return InputBackend::CapabilityAnswer{kCapsKeyboard, true};
        });
    ASSERT_TRUE(a.backend->AttachDevice("/dev/null"));

    a.backend->SetGrabDesiredForTest(true);
    EXPECT_EQ(a.backend->GetGrabAttemptCountForTest(), 0u);

    a.backend->RetryFailedGrabsForTest();
    EXPECT_EQ(a.backend->GetGrabAttemptCountForTest(), 1u);

    // The reconciliation must keep retrying, not latch "grab attempted"
    // and silently stop after the first transient EBUSY.
    a.backend->RetryFailedGrabsForTest();
    EXPECT_EQ(a.backend->GetGrabAttemptCountForTest(), 2u);
}

} // namespace
