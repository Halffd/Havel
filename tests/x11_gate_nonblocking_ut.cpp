// X11 active-window async refresh - the "hotkeys stall under X11/IO load"
// fix. The conditional-hotkey gate used to invalidate the active-window
// cache and re-query X11 SYNCHRONOUSLY on the input thread on every press;
// a slow or wedged X server then stalled every hotkey.
//
// These tests prove, without an X server:
//   1. getActiveWindowTitle()/getActiveWindow() never block on the refresh
//      worker, even while the worker is stuck in a slow query;
//   2. a focus event (serial bump) makes activeWindowGateFresh() false
//      until the worker publishes, then true again (fail-closed freshness);
//   3. invalidateActiveWindowCache() does NOT clear last-known values, so
//      conditional reads cannot flap to "no active window" mid-refresh.
//
// Mutation check: restoring a synchronous getter fails (1); restoring
// cache-clearing invalidation fails (3).

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "core/window/backends/X11Backend.hpp"

namespace {

using Clock = std::chrono::steady_clock;

long long msSince(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t)
        .count();
}

TEST(X11GateNonBlocking, GetterDoesNotBlockOnSlowWorker) {
    havel::X11Backend backend;
    std::atomic<bool> release{false};
    backend.setActiveWindowRefreshHookForTest([&] {
        while (!release.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    });
    backend.setActiveWindowCacheForTest(7, "Genshin Impact", "steam_app_default");

    auto t0 = Clock::now();
    // Force a refresh that will now hang in the hook.
    backend.invalidateActiveWindowCache();
    std::string title = backend.getActiveWindowTitle();
    auto id = backend.getActiveWindow();
    long long elapsed = msSince(t0);
    EXPECT_LT(elapsed, 100) << "getter blocked on the in-flight refresh";
    EXPECT_EQ(title, "Genshin Impact"); // last-known, not cleared
    EXPECT_EQ(id, 7);
    EXPECT_FALSE(backend.activeWindowGateFresh()); // refresh in flight

    release.store(true);
    // Let the worker publish, then freshness returns.
    for (int i = 0; i < 200 && !backend.activeWindowGateFresh(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(backend.activeWindowGateFresh());
}

TEST(X11GateNonBlocking, FocusEventFailsClosedUntilPublished) {
    havel::X11Backend backend;
    backend.setActiveWindowRefreshHookForTest([] {});
    backend.setActiveWindowCacheForTest(7, "kitty", "kitty");
    ASSERT_TRUE(backend.activeWindowGateFresh());

    backend.simulateFocusEventForTest();
    EXPECT_FALSE(backend.activeWindowGateFresh());

    // Kick the worker (invalidate marks stale + requests a refresh) and
    // wait for publication.
    backend.invalidateActiveWindowCache();
    for (int i = 0; i < 200 && !backend.activeWindowGateFresh(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(backend.activeWindowGateFresh());
}

TEST(X11GateNonBlocking, InvalidateKeepsLastKnownValues) {
    havel::X11Backend backend;
    backend.setActiveWindowRefreshHookForTest([] {});
    backend.setActiveWindowCacheForTest(7, "mpv", "mpv");

    backend.invalidateActiveWindowCache();
    // The old implementation zeroed the whole snapshot, so conditional
    // reads flapped to "no active window" mid-refresh.
    EXPECT_EQ(backend.getActiveWindowTitle(), "mpv");
    EXPECT_EQ(backend.getActiveWindow(), 7);
}

} // namespace
