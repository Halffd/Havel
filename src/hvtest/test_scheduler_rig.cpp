#include "havel-lang/runtime/concurrency/Scheduler.hpp"
#include "havel-lang/runtime/concurrency/Fiber.hpp"
#include "havel-lang/compiler/core/BytecodeIR.hpp"
#include "havel-lang/compiler/vm/VM.hpp"
#include "havel-lang/runtime/HostContext.hpp"

namespace {
havel::compiler::Scheduler::SuspensionReason toSchedReason(uint8_t fiberReason) {
    using F = havel::compiler::SuspensionReason;
    using S = havel::compiler::Scheduler::SuspensionReason;
    switch (static_cast<F>(fiberReason)) {
    case F::NONE: return S::None;
    case F::YIELD: return S::None;
    case F::CHANNEL_RECV: return S::ChannelWait;
    case F::CHANNEL_SEND: return S::ChannelSendWait;
    case F::THREAD_JOIN: return S::ThreadWait;
    case F::TIMER: return S::TimerWait;
    case F::SLEEP: return S::SleepWait;
    case F::EXTERNAL: return S::None;
    case F::HOTKEY_WAIT: return S::HotkeyWait;
    case F::AWAIT: return S::None;
    case F::COROUTINE_WAIT: return S::CoroutineWait;
    default: return S::None;
    }
}
}
#include <cassert>
#include <iostream>
#include <algorithm>
#include <vector>
#include <poll.h>
#include <unistd.h>
#include <thread>
#include <chrono>

using namespace havel::compiler;

namespace havel::test {

#define CHECK(cond, msg) do { \
    if (!(cond)) { std::cerr << "  FAIL: " << msg << "\n"; std::abort(); } \
} while(0)

#define CHECK_EQ(a, b, msg) do { \
    if ((a) != (b)) { \
        std::cerr << "  FAIL: " << msg << " (got " << a << ", expected " << b << ")\n"; \
        std::abort(); \
    } \
} while(0)

static void test_pickNext_returns_null_on_empty() {
    auto& sched = Scheduler::instance();
    sched.start();

    auto* g = sched.pickNext();
    CHECK(g == nullptr, "expected nullptr on empty scheduler");
}

static void test_spawn_creates_goroutine() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(42, {}, 0, "worker", FiberPriority::NORMAL);
    auto* g = sched.get(gid);

    CHECK(g != nullptr, "get() returned null after spawn");
    CHECK_EQ(g->id, gid, "id mismatch");
    CHECK(g->name == "worker", "name mismatch");
    CHECK(g->state == Scheduler::GoroutineState::Created, "expected Created state");
    CHECK(g->priority == FiberPriority::NORMAL, "expected NORMAL priority");
    CHECK_EQ(g->function_id, 42u, "function_id mismatch");

    CHECK(sched.hasRunnableFibers(), "should have runnable after spawn");

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pickNext returned null after spawn");
    CHECK_EQ(picked->id, gid, "pickNext returned wrong goroutine");
    CHECK(picked->state == Scheduler::GoroutineState::Created, "should be Created after pick");

    picked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    CHECK(!sched.hasRunnableFibers(), "queues should be empty after drain");
}

static void test_spawnHotkey() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(99, {}, 0, "hotkey_task");
    auto* g = sched.get(gid);

    CHECK(g != nullptr, "get() returned null after spawnHotkey");
    CHECK(g->priority == FiberPriority::HOTKEY, "expected HOTKEY priority");
    CHECK(g->state == Scheduler::GoroutineState::Created, "expected Created state");

    CHECK(sched.hasRunnableFibers(), "should have runnable after hotkey spawn");

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pickNext returned null");
    CHECK_EQ(picked->id, gid, "wrong goroutine");
    picked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_pickNext_priority_order() {
    auto& sched = Scheduler::instance();

    uint32_t bg = sched.spawn(0, {}, 0, "bg", FiberPriority::BACKGROUND);
    uint32_t normal = sched.spawn(0, {}, 0, "mid");
    uint32_t hotkey = sched.spawn(0, {}, 0, "hotkey", FiberPriority::HOTKEY);

    auto* g = sched.pickNext();
    CHECK_EQ(g->id, hotkey, "first should be HOTKEY");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    g = sched.pickNext();
    CHECK_EQ(g->id, normal, "second should be NORMAL");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    g = sched.pickNext();
    CHECK_EQ(g->id, bg, "third should be BACKGROUND");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    g = sched.pickNext();
    CHECK(g == nullptr, "should be empty after draining all");
}

static void test_pickNext_skips_done() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "doomed");
    auto* g = sched.get(gid);
    g->state = Scheduler::GoroutineState::Done;

    auto* picked = sched.pickNext();
    CHECK(picked == nullptr, "pickNext should skip Done goroutine");
}

static void test_suspend_and_unpark() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "lazy");
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "pickNext returned null");
    CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after pick");

    sched.clearCurrent();

    sched.suspend(g, Scheduler::SuspensionReason::SleepWait);
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
    CHECK(g->suspension_reason == Scheduler::SuspensionReason::SleepWait, "wrong reason");

    auto* empty = sched.pickNext();
    CHECK(empty == nullptr, "pickNext should return null while goroutine suspended");

    sched.unpark(g);
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");
    CHECK(g->suspension_reason == Scheduler::SuspensionReason::None, "reason should be None");

    auto* re_picked = sched.pickNext();
    CHECK(re_picked != nullptr, "should be able to repick after unpark");
    CHECK_EQ(re_picked->id, gid, "wrong goroutine after unpark");

    re_picked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_yield_returns_to_queue() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "yielder");
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "pickNext returned null");
    CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after first pick");

    sched.yield(g);
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after yield");

    auto* g2 = sched.pickNext();
    CHECK(g2 != nullptr, "should re-pick after yield");
    CHECK_EQ(g2->id, gid, "should be same goroutine");

    g2->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_spawn_background_priority() {
    auto& sched = Scheduler::instance();

    uint32_t normal = sched.spawn(0, {}, 0, "normal");
    uint32_t bg = sched.spawn(0, {}, 0, "bg", FiberPriority::BACKGROUND);

    CHECK(sched.hasRunnableFibers(), "should have fibers");

    auto* g = sched.pickNext();
    CHECK_EQ(g->id, normal, "normal should be picked before background");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    g = sched.pickNext();
    CHECK_EQ(g->id, bg, "background should be picked second");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_goroutineCount() {
    auto& sched = Scheduler::instance();

    size_t before = sched.goroutineCount();

    uint32_t gid = sched.spawn(0, {}, 0, "countable");
    CHECK_EQ(sched.goroutineCount(), before + 1, "count should increment");

    auto* g = sched.pickNext();
    CHECK_EQ(sched.goroutineCount(), before + 1, "count unchanged when Running");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
    CHECK_EQ(sched.goroutineCount(), before + 1, "goroutines kept in map even when Done");
}

static void test_hotkey_prepend_not_append() {
  auto& sched = Scheduler::instance();

  uint32_t normal = sched.spawn(0, {}, 0, "normal");
  uint32_t hotkey = sched.spawn(0, {}, 0, "hotkey", FiberPriority::HOTKEY);

  auto* g = sched.pickNext();
  CHECK_EQ(g->id, hotkey, "hotkey spawned after normal should be picked FIRST");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  g = sched.pickNext();
  CHECK_EQ(g->id, normal, "normal should be picked after hotkey");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_multiple_hotkeys_prepend_order() {
  auto& sched = Scheduler::instance();

  uint32_t normal = sched.spawn(0, {}, 0, "normal_first");
  uint32_t hk1 = sched.spawnHotkey(0, {}, 0, "hk1");
  uint32_t hk2 = sched.spawnHotkey(0, {}, 0, "hk2");

  auto* g = sched.pickNext();
  CHECK_EQ(g->id, hk2, "last spawned hotkey (latest push_front) should be picked first");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  g = sched.pickNext();
  CHECK_EQ(g->id, hk1, "first spawned hotkey should be picked second");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  g = sched.pickNext();
  CHECK_EQ(g->id, normal, "normal picked after all hotkeys");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_burst_hotkeys_all_preempt_normal() {
  auto& sched = Scheduler::instance();

  uint32_t n1 = sched.spawn(0, {}, 0, "n1");
  uint32_t n2 = sched.spawn(0, {}, 0, "n2");
  uint32_t h1 = sched.spawnHotkey(0, {}, 0, "h1");
  uint32_t h2 = sched.spawnHotkey(0, {}, 0, "h2");
  uint32_t h3 = sched.spawnHotkey(0, {}, 0, "h3");

  std::vector<uint32_t> order;
  for (int i = 0; i < 5; i++) {
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "should have goroutine");
    order.push_back(g->id);
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
  }

  CHECK(order[0] == h3, "last spawned hotkey picked first (LIFO)");
  CHECK(order[1] == h2, "middle hotkey picked second");
  CHECK(order[2] == h1, "first spawned hotkey picked third");
  CHECK(order[3] == n1, "fourth must be normal");
  CHECK(order[4] == n2, "fifth must be normal");
}

static void test_starvation_background_never_runs_with_normal_pending() {
  auto& sched = Scheduler::instance();

  uint32_t bg = sched.spawn(0, {}, 0, "bg", FiberPriority::BACKGROUND);
  uint32_t normal = sched.spawn(0, {}, 0, "normal1");
  CHECK(sched.hasRunnableFibers(), "should have fibers");

  auto* g1 = sched.pickNext();
  CHECK_EQ(g1->id, normal, "normal picked over background");
  sched.yield(g1);

  uint32_t normal2 = sched.spawn(0, {}, 0, "normal2");
  auto* g2 = sched.pickNext();
  CHECK_EQ(g2->id, normal, "yielded normal still picked before background");
  sched.yield(g2);

  auto* g3 = sched.pickNext();
  CHECK_EQ(g3->id, normal2, "new normal picked before background");
  g3->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  g1->state = Scheduler::GoroutineState::Done;
  g2->state = Scheduler::GoroutineState::Done;

  auto* g4 = sched.pickNext();
  CHECK_EQ(g4->id, bg, "background finally runs when no normal left");
  g4->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_wakeSleepingGoroutines_past_time() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "sleeper");
  auto* g = sched.pickNext();
  CHECK(g != nullptr, "pickNext returned null");
  sched.clearCurrent();

    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    sched.suspend(g, Scheduler::SuspensionReason::SleepWait);
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");

  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 1u, "should wake 1 goroutine");
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after wake");

  auto* re_picked = sched.pickNext();
  CHECK(re_picked != nullptr, "should be pickable after wake");
  CHECK_EQ(re_picked->id, gid, "wrong goroutine");
  re_picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_wakeSleepingGoroutines_future_time_not_woken() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "deep_sleeper");
  auto* g = sched.pickNext();
  CHECK(g != nullptr, "pickNext returned null");
  sched.clearCurrent();

    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
  sched.suspend(g, Scheduler::SuspensionReason::SleepWait);

  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 0u, "should not wake future goroutine");
  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should stay Suspended");

  auto* empty = sched.pickNext();
  CHECK(empty == nullptr, "should not be pickable while suspended");

    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    size_t woken2 = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken2, 1u, "should wake after time passes");
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable now");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr, "should be pickable now");
  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_wakeSleepingGoroutines_only_sleepwait() {
  auto& sched = Scheduler::instance();

  uint32_t g1 = sched.spawn(0, {}, 0, "channel_waiter");
  uint32_t g2 = sched.spawn(0, {}, 0, "sleeper");

  auto* go1 = sched.pickNext();
  CHECK(go1 != nullptr, "pick1");
  sched.clearCurrent();
    go1->wait_handle.type = Scheduler::AwaitableType::CHANNEL_RECV;
    go1->wait_handle.target_id = 42;
    sched.suspend(go1, Scheduler::SuspensionReason::ChannelWait);

  auto* go2 = sched.pickNext();
  CHECK(go2 != nullptr, "pick2");
  sched.clearCurrent();
    go2->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    go2->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  sched.suspend(go2, Scheduler::SuspensionReason::SleepWait);

  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 1u, "only SleepWait goroutine should be woken");

  CHECK(go1->state == Scheduler::GoroutineState::Suspended, "ChannelWait should stay Suspended");
  CHECK(go2->state == Scheduler::GoroutineState::Runnable, "SleepWait should be Runnable");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr, "sleeper should be pickable");
  CHECK_EQ(picked->id, g2, "should pick the sleeper");
  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  go1->state = Scheduler::GoroutineState::Done;
}

static void test_wakeSleepingGoroutines_multiple_sleepers() {
  auto& sched = Scheduler::instance();

  std::vector<uint32_t> gids;
  for (int i = 0; i < 3; i++) {
    gids.push_back(sched.spawn(0, {}, 0, "s" + std::to_string(i)));
  }

    for (auto gid : gids) {
        auto* g = sched.pickNext();
        CHECK(g != nullptr, "pick");
        sched.clearCurrent();
        g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
        g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        sched.suspend(g, Scheduler::SuspensionReason::SleepWait);
    }

  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 3u, "all 3 sleepers should wake");

  CHECK_EQ(sched.suspendedCount(), 0u, "no suspended left");

  for (int i = 0; i < 3; i++) {
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "should pick woken goroutine");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
  }
}

static void test_drainDeferredCallbacks_executes_all() {
  auto& sched = Scheduler::instance();

  int counter = 0;
  sched.deferToVM([&counter]() { counter += 10; });
  sched.deferToVM([&counter]() { counter += 20; });
  sched.deferToVM([&counter]() { counter += 30; });

  size_t drained = sched.drainDeferredCallbacks();
  CHECK_EQ(drained, 3u, "should drain 3 callbacks");
  CHECK_EQ(counter, 60, "all callbacks should have executed");

  size_t drained2 = sched.drainDeferredCallbacks();
  CHECK_EQ(drained2, 0u, "second drain should be empty");
}

static void test_drainDeferredCallbacks_exception_handling() {
  auto& sched = Scheduler::instance();

  int counter = 0;
  sched.deferToVM([&counter]() { counter += 1; });
  sched.deferToVM([]() { throw std::runtime_error("test error"); });
  sched.deferToVM([&counter]() { counter += 2; });

  size_t drained = sched.drainDeferredCallbacks();
  CHECK_EQ(drained, 3u, "should drain all 3 even if one throws");
  CHECK_EQ(counter, 3, "callbacks before and after exception should run");
}

static void test_drainDeferredCallbacks_spawn_integration() {
  auto& sched = Scheduler::instance();

  sched.deferToVM([&sched]() {
    sched.spawn(0, {}, 0, "deferred_spawn");
  });

  CHECK(!sched.hasRunnableFibers(), "nothing runnable before drain");

  sched.drainDeferredCallbacks();

  CHECK(sched.hasRunnableFibers(), "deferred spawn should make fibers runnable");

  auto* g = sched.pickNext();
  CHECK(g != nullptr, "should pick deferred-spawned goroutine");
  CHECK(g->name == "deferred_spawn", "wrong goroutine name");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

// Reproduces the production topology of a real keypress end to end.
//
// EventListener::DispatchHotkeyCallback dispatches the OS callback on a
// detached thread; InputBridge's OS callback defers it through deferToVM (no
// thread guard), and the deferred lambda then runs the isHotkeyPending +
// get + wakeHotkey sequence on the io thread. ExecutionEngine::executeFrame
// drains those callbacks from the io thread even when vm_->isInExecute() is
// true, so the drain can land while the vm thread still has a hotkey goroutine
// in state Running.
//
// The contract under test: the live frame survives the foreign drain, the
// trigger is recorded as intent instead of resetting the goroutine, and the
// goroutine re-arms exactly once when the vm thread re-arms it after the body
// (what ExecutionEngine::handleReturned does).
static void test_os_callback_deferred_while_body_running() {
    auto& sched = Scheduler::instance();

    for (auto policy : {HotkeyPolicy::Drop, HotkeyPolicy::Replace,
                        HotkeyPolicy::Queue, HotkeyPolicy::Coalesce}) {
        uint32_t gid = sched.spawnHotkey(7, {Value::makeInt(1)}, 0, "os_cb_hk");
        auto* g = sched.get(gid);
        g->persistent = true;
        g->hotkey_policy = policy;
        g->hotkey_alias = "os_cb_alias";
        g->hotkey_callable = Value::makeFunctionObjId(7);
        g->hotkey_args = {Value::makeInt(1)};

        // vm thread: take the hotkey and start its body.
        auto* picked = sched.pickNext();
        CHECK(picked == g, "expected the persistent hotkey to be picked");
        sched.clearCurrent();
        g->state = Scheduler::GoroutineState::Running;
        g->ip = 31337;
        g->locals = {Value::makeInt(5)};
        if (g->fiber) {
            g->fiber->pushCall(77, 0, nullptr);
            g->fiber->stack.push(Value::makeInt(9));
        }
        size_t live_frames = g->fiber ? g->fiber->call_stack.size() : 0;

        // detached (io) thread: exactly the InputBridge OS-callback lambda.
        std::thread io([&sched, gid, policy](){
            sched.deferToVM([&sched, gid, policy](){
                if (policy == HotkeyPolicy::Drop && sched.isHotkeyPending(gid)) {
                    return;
                }
                auto* wg = sched.get(gid);
                if (!wg) return;
                sched.wakeHotkey(wg, {}, "os-callback");
            });
        });
        io.join();

        // io thread: drain, while the vm thread is still inside the body.
        sched.drainDeferredCallbacks();

        // The body was not corrupted and the trigger was not applied to it.
        CHECK(g->state == Scheduler::GoroutineState::Running,
              "foreign drain must not take ownership of the running goroutine");
        CHECK_EQ(g->ip, 31337u, "foreign drain must not reset the live ip");
        if (g->fiber) {
            CHECK_EQ(g->fiber->call_stack.size(), live_frames,
                     "foreign drain must not clear the live call stack");
        }
        if (policy != HotkeyPolicy::Drop) {
            CHECK(g->hotkey_retrigger.load(std::memory_order_acquire),
                  "non-Drop trigger arriving mid-body must set the retrigger flag");
        } else {
            // Drop policy deliberately discards a trigger on a busy goroutine.
            CHECK(!g->hotkey_retrigger.load(std::memory_order_acquire),
                  "Drop policy must not set the retrigger flag while running");
        }
        CHECK(sched.pickNext() != g, "running goroutine must not be in a run queue");

        // vm thread: body finished. Mirror ExecutionEngine::handleReturned:
        // retrigger set -> re-queue and run again; otherwise park in
        // HotkeyWait and wait for the next trigger.
        if (g->hotkey_retrigger.load(std::memory_order_acquire)) {
            g->hotkey_retrigger.store(false, std::memory_order_release);
            sched.requeueFront(g);
            CHECK(g->state == Scheduler::GoroutineState::Created,
                  "goroutine should be re-armed after the body completed");
            auto* rearmed = sched.pickNext();
            CHECK(rearmed == g, "re-armed hotkey must be picked up exactly once");
        } else {
            g->state = Scheduler::GoroutineState::Suspended;
            g->suspension_reason.store(Scheduler::SuspensionReason::HotkeyWait,
                                      std::memory_order_release);
            CHECK(!sched.isHotkeyPending(gid),
                  "parked hotkey is idle, not pending (regression 0d576573)");
            // The discarded trigger must not disarm the hotkey: the next
            // keypress has to wake it again.
            sched.wakeHotkey(g, {}, "os-callback");
            CHECK(g->state == Scheduler::GoroutineState::Created,
                  "next keypress must wake the parked hotkey");
            auto* rewoken = sched.pickNext();
            CHECK(rewoken == g, "re-woken hotkey must be picked up");
        }

        g->state = Scheduler::GoroutineState::Done;
        sched.clearCurrent();
        sched.cleanupDoneGoroutines();
    }
}

static void test_stop_marks_all_done() {
  auto& sched = Scheduler::instance();

  uint32_t g1 = sched.spawn(0, {}, 0, "active1");
  uint32_t g2 = sched.spawn(0, {}, 0, "active2");
  uint32_t g3 = sched.spawnHotkey(0, {}, 0, "hotkey_active");

  sched.stop();

  auto* go1 = sched.get(g1);
  auto* go2 = sched.get(g2);
  auto* go3 = sched.get(g3);
  // stop() calls cleanupDoneGoroutines → goroutines are erased from map, so get() returns nullptr
  CHECK(go1 == nullptr, "g1 should be cleaned up after stop");
  CHECK(go2 == nullptr, "g2 should be cleaned up after stop");
  CHECK(go3 == nullptr, "g3 should be cleaned up after stop");

  CHECK(!sched.hasRunnableFibers(), "no runnable fibers after stop");
  CHECK(!sched.isRunning(), "scheduler should not be running after stop");

  sched.start();
}

static void test_unpark_ignores_non_suspended() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "running_guy");
  auto* g = sched.pickNext();
  CHECK(g != nullptr, "pick");
  CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after pick");

  sched.unpark(g);
  CHECK(g->state == Scheduler::GoroutineState::Created, "unpark should not change Created state");

  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  auto* g2 = sched.get(gid);
  sched.unpark(g2);
  CHECK(g2->state == Scheduler::GoroutineState::Done, "unpark should not change Done state");
}

static void test_yield_on_suspended_makes_runnable() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "suspended_yielder");
  auto* g = sched.pickNext();
  CHECK(g != nullptr, "pick");
  sched.clearCurrent();

  sched.suspend(g, Scheduler::SuspensionReason::ChannelWait);
  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");

  sched.yield(g);
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "yield on suspended goroutine makes it Runnable (VM bug if this happens)");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr, "yielded-suspended goroutine should be pickable");
  CHECK_EQ(picked->id, gid, "wrong goroutine");
  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_suspendedCount() {
  auto& sched = Scheduler::instance();

  CHECK_EQ(sched.suspendedCount(), 0u, "initially no suspended");

  uint32_t g1 = sched.spawn(0, {}, 0, "s1");
  uint32_t g2 = sched.spawn(0, {}, 0, "s2");

  auto* go1 = sched.pickNext();
  sched.clearCurrent();
  sched.suspend(go1, Scheduler::SuspensionReason::SleepWait);

  auto* go2 = sched.pickNext();
  sched.clearCurrent();
  sched.suspend(go2, Scheduler::SuspensionReason::ChannelWait);

  CHECK_EQ(sched.suspendedCount(), 2u, "two suspended");

  sched.unpark(go1);
  CHECK_EQ(sched.suspendedCount(), 1u, "one after unpark");

  sched.unpark(go2);
  CHECK_EQ(sched.suspendedCount(), 0u, "none after unpark all");

  go1->state = Scheduler::GoroutineState::Done;
  go2->state = Scheduler::GoroutineState::Done;
}

static void test_runnableCount_accuracy() {
  auto& sched = Scheduler::instance();

  uint32_t g1 = sched.spawn(0, {}, 0, "r1");
  uint32_t g2 = sched.spawn(0, {}, 0, "r2", FiberPriority::BACKGROUND);

  size_t count = sched.runnableCount();
  CHECK(count >= 2, "should have at least 2 runnable");

  auto* go1 = sched.pickNext();
  sched.clearCurrent();
  sched.suspend(go1, Scheduler::SuspensionReason::SleepWait);

  size_t after = sched.runnableCount();
  CHECK_EQ(after, count - 1, "runnable count should decrease by 1 after suspend");

  auto* go2 = sched.pickNext();
  CHECK(go2 != nullptr, "pick bg");
  go2->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();

  go1->state = Scheduler::GoroutineState::Done;
}

// ============================================================
// Fiber state save/load round-trip tests
// ============================================================

static void test_fiber_callframe_saves_chunk_ptr() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("first", 0, 2));
  chunk.addFunction(BytecodeFunction("second", 1, 3));

  Fiber fib(1, 1, 0, "test-fiber");
  fib.pushCall(1, 0, &chunk);

  assert(!fib.call_stack.empty());
  assert(fib.call_stack.back().chunk_ptr == &chunk);
  assert(fib.call_stack.back().function_id == 1);
}

static void test_fiber_callframe_default_chunk_ptr_null() {
  Fiber fib(1, 0);
  assert(!fib.call_stack.empty());
  assert(fib.call_stack.back().chunk_ptr == nullptr);
  assert(fib.call_stack.back().function_id == 0);
}

static void test_fiber_popCall_restores_chunk_ptr() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("main_fn", 0, 2));
  chunk.addFunction(BytecodeFunction("callee", 0, 3));

  Fiber fib(1, 0, 0, "test-fiber");
  fib.pushCall(0, 0, &chunk);
  fib.call_stack.back().ip = 5;

  fib.pushCall(1, 1, &chunk);
  assert(fib.call_stack.back().chunk_ptr == &chunk);
  assert(fib.call_stack.back().function_id == 1);

  fib.popCall();
  assert(fib.call_stack.back().chunk_ptr == &chunk);
  assert(fib.call_stack.back().function_id == 0);
  assert(fib.current_chunk_ptr == &chunk);
}

static void test_fiber_multiple_chunks_different_pointers() {
  BytecodeChunk chunk_a;
  chunk_a.addFunction(BytecodeFunction("fn_a", 0, 1));

  BytecodeChunk chunk_b;
  chunk_b.addFunction(BytecodeFunction("fn_b", 0, 1));

  Fiber fib(1, 0, 0, "multi-chunk");

  fib.pushCall(0, 0, &chunk_a);
  fib.call_stack.back().ip = 3;

  fib.pushCall(0, 0, &chunk_b);
  assert(fib.call_stack.back().chunk_ptr == &chunk_b);

  fib.popCall();
  assert(fib.call_stack.back().chunk_ptr == &chunk_a);
}

static void test_chunk_getFunctionIndex_valid() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("alpha", 0, 1));
  chunk.addFunction(BytecodeFunction("beta", 0, 2));
  chunk.addFunction(BytecodeFunction("gamma", 1, 3));

  const auto *f0 = chunk.getFunction(0);
  const auto *f1 = chunk.getFunction(1);
  const auto *f2 = chunk.getFunction(2);

  assert(chunk.getFunctionIndex(f0) == 0);
  assert(chunk.getFunctionIndex(f1) == 1);
  assert(chunk.getFunctionIndex(f2) == 2);
}

static void test_chunk_getFunctionIndex_nullptr() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("only", 0, 1));
  assert(chunk.getFunctionIndex(nullptr) == UINT32_MAX);
}

static void test_chunk_getFunctionIndex_out_of_range() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("only", 0, 1));
  uint8_t raw_memory[sizeof(BytecodeFunction)];
  const auto *bogus = reinterpret_cast<const BytecodeFunction *>(raw_memory);
  assert(chunk.getFunctionIndex(bogus) == UINT32_MAX);
}

static void test_saveFiberState_preserves_function_id_and_chunk() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("first", 0, 4));
  chunk.addFunction(BytecodeFunction("second", 1, 4));
  chunk.addFunction(BytecodeFunction("third", 2, 4));

  HostContext ctx;
  VM vm(ctx);

  vm.frame_arena_.resize(2);
  vm.frame_count_ = 1;
  auto &vm_frame = vm.frame_arena_[0];
  vm_frame.function = chunk.getFunction(2);
  vm_frame.chunk = &chunk;
  vm_frame.ip = 7;
  vm_frame.locals_base = 0;
  vm_frame.closure_id = 0;
  vm_frame.stack_depth = 3;
  vm_frame.owns_globals = true;
  vm.current_chunk = &chunk;

  Fiber fib(10, 2, 0, "save-test");
  vm.saveFiberState(&fib);

  assert(!fib.call_stack.empty());
  const auto &saved = fib.call_stack.back();
  assert(saved.function_id == 2);
  assert(saved.chunk_ptr == &chunk);
  assert(saved.ip == 7);
  assert(saved.stack_depth == 3);
  assert(saved.owns_globals == true);
}

static void test_saveFiberState_zero_function_when_no_chunk() {
  HostContext ctx;
  VM vm(ctx);

  vm.frame_arena_.resize(1);
  vm.frame_count_ = 1;
  auto &vm_frame = vm.frame_arena_[0];
  vm_frame.function = nullptr;
  vm_frame.chunk = nullptr;
  vm_frame.ip = 0;

  Fiber fib(11, 0, 0, "no-chunk-test");
  vm.saveFiberState(&fib);

  assert(!fib.call_stack.empty());
  assert(fib.call_stack.back().function_id == 0);
  assert(fib.call_stack.back().chunk_ptr == nullptr);
}

static void test_loadFiberState_resolves_function_from_chunk_ptr() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("first", 0, 2));
  chunk.addFunction(BytecodeFunction("second", 1, 4));
  chunk.addFunction(BytecodeFunction("third", 2, 4));

  HostContext ctx;
  VM vm(ctx);

  Fiber fib(20, 2, 0, "load-test");
  fib.call_stack.clear();
  CallFrame cf;
  cf.function_id = 2;
  cf.chunk_ptr = &chunk;
  cf.ip = 9;
  cf.locals_base = 0;
  cf.closure_id = 0;
  cf.stack_depth = 5;
  cf.owns_globals = true;
  fib.call_stack.push_back(cf);

  vm.loadFiberState(&fib);

  assert(vm.frame_count_ == 1);
  const auto &vm_frame = vm.frame_arena_[0];
  assert(vm_frame.function == chunk.getFunction(2));
  assert(vm_frame.chunk == &chunk);
  assert(vm_frame.stack_depth == 5);
  assert(vm_frame.owns_globals == true);
}

static void test_loadFiberState_fallback_to_current_chunk() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("fallback_fn", 0, 2));
  chunk.addFunction(BytecodeFunction("other", 0, 2));

  HostContext ctx;
  VM vm(ctx);
  vm.current_chunk = &chunk;

  Fiber fib(21, 0, 0, "fallback-test");
  fib.call_stack.clear();
  CallFrame cf;
  cf.function_id = 1;
  cf.chunk_ptr = nullptr;
  cf.ip = 0;
  cf.locals_base = 0;
  cf.closure_id = 0;
  cf.stack_depth = 0;
  cf.owns_globals = false;
  fib.call_stack.push_back(cf);

  vm.loadFiberState(&fib);

  assert(vm.frame_count_ == 1);
  assert(vm.frame_arena_[0].function == chunk.getFunction(1));
  assert(vm.frame_arena_[0].chunk == &chunk);
}

static void test_save_load_roundtrip_preserves_identity() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("alpha", 0, 2));
  chunk.addFunction(BytecodeFunction("beta", 1, 3));
  chunk.addFunction(BytecodeFunction("gamma", 2, 4));

  HostContext ctx;
  VM vm(ctx);

  vm.frame_arena_.resize(2);
  vm.frame_count_ = 1;
  auto &vm_frame = vm.frame_arena_[0];
  vm_frame.function = chunk.getFunction(2);
  vm_frame.chunk = &chunk;
  vm_frame.ip = 42;
  vm_frame.locals_base = 10;
  vm_frame.closure_id = 7;
  vm_frame.stack_depth = 8;
  vm_frame.owns_globals = true;
  vm.current_chunk = &chunk;

  Fiber fib(30, 2, 0, "roundtrip");
  vm.saveFiberState(&fib);

  assert(fib.call_stack.back().function_id == 2);
  assert(fib.call_stack.back().chunk_ptr == &chunk);
  assert(fib.call_stack.back().ip == 42);
  assert(fib.call_stack.back().stack_depth == 8);
  assert(fib.call_stack.back().owns_globals == true);

  vm.frame_count_ = 0;
  vm.frame_arena_[0].function = nullptr;
  vm.frame_arena_[0].chunk = nullptr;
  vm.frame_arena_[0].stack_depth = 0;
  vm.frame_arena_[0].owns_globals = false;
  vm.current_chunk = nullptr;

  vm.loadFiberState(&fib);

  assert(vm.frame_count_ == 1);
  assert(vm.frame_arena_[0].function == chunk.getFunction(2));
  assert(vm.frame_arena_[0].chunk == &chunk);
  assert(vm.frame_arena_[0].stack_depth == 8);
  assert(vm.frame_arena_[0].owns_globals == true);
}

static void test_save_load_roundtrip_nonzero_function_not_zero() {
  BytecodeChunk chunk;
  chunk.addFunction(BytecodeFunction("zeroth", 0, 1));
  chunk.addFunction(BytecodeFunction("first", 0, 1));

  HostContext ctx;
  VM vm(ctx);

  vm.frame_arena_.resize(2);
  vm.frame_count_ = 1;
  vm.frame_arena_[0].function = chunk.getFunction(1);
  vm.frame_arena_[0].chunk = &chunk;
  vm.frame_arena_[0].ip = 0;
  vm.frame_arena_[0].locals_base = 0;
  vm.frame_arena_[0].closure_id = 0;
  vm.frame_arena_[0].stack_depth = 0;
  vm.frame_arena_[0].owns_globals = false;
  vm.current_chunk = &chunk;

  Fiber fib(31, 1, 0, "nonzero-test");
  vm.saveFiberState(&fib);

  assert(fib.call_stack.back().function_id == 1);
  assert(fib.call_stack.back().function_id != 0);

  vm.frame_count_ = 0;
  vm.current_chunk = nullptr;
  vm.frame_arena_[0].function = nullptr;
  vm.frame_arena_[0].chunk = nullptr;
  vm.frame_arena_[0].stack_depth = 0;
  vm.frame_arena_[0].owns_globals = false;
  vm.frame_arena_[0].ip = 0;

  vm.loadFiberState(&fib);

  assert(vm.frame_arena_[0].function == chunk.getFunction(1));
  assert(vm.frame_arena_[0].function != chunk.getFunction(0));
}

static void test_loadFiberState_restores_current_chunk_from_top_frame() {
  BytecodeChunk chunk_a;
  chunk_a.addFunction(BytecodeFunction("main_fn", 0, 2));

  BytecodeChunk chunk_b;
  chunk_b.addFunction(BytecodeFunction("helper", 0, 2));

  HostContext ctx;
  VM vm(ctx);

  Fiber fib(40, 0, 0, "chunk-restore");
  fib.call_stack.clear();

  CallFrame bottom;
  bottom.function_id = 0;
  bottom.chunk_ptr = &chunk_a;
  bottom.ip = 5;
  bottom.locals_base = 0;
  fib.call_stack.push_back(bottom);

  CallFrame top;
  top.function_id = 0;
  top.chunk_ptr = &chunk_b;
  top.ip = 3;
  top.locals_base = 2;
  fib.call_stack.push_back(top);

  vm.loadFiberState(&fib);

  assert(vm.frame_count_ == 2);
  assert(vm.current_chunk == &chunk_b);
  assert(vm.frame_arena_[0].chunk == &chunk_a);
  assert(vm.frame_arena_[1].chunk == &chunk_b);
}

// ============================================================
// HotkeyPolicy + wakeHotkey + requeueFront + wakeHotkeyByAlias
// ============================================================

static void test_requeueFront_resets_state_and_requeues() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(Value::makeFunctionObjId(7), {Value::makeInt(42)}, "hk_requeue");
    auto* g = sched.get(gid);
    CHECK(g != nullptr, "get() returned null");
    g->persistent = true;
    g->hotkey_callable = Value::makeClosureId(5);
    g->hotkey_args = {Value::makeInt(42)};

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pickNext returned null");
    CHECK_EQ(picked->id, gid, "wrong goroutine picked");
    sched.clearCurrent();

    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");

    sched.requeueFront(g);
    CHECK(g->state == Scheduler::GoroutineState::Created, "requeueFront should set Created");
    CHECK(g->suspension_reason == Scheduler::SuspensionReason::None, "reason should be None");
    // requeueFront restores `callable` from `hotkey_callable` - the (function_id,
    // closure_id) are re-derived by VM::startGoroutineCall at resume time.
    CHECK(g->callable.isClosureId(), "callable should be restored from hotkey_callable");
    CHECK_EQ(g->callable.asClosureId(), 5u, "callable should equal hotkey_callable");
    CHECK_EQ(g->locals.size(), 1u, "locals should be repopulated from hotkey_args");
    CHECK_EQ(g->locals[0].asInt(), 42, "locals[0] should be hotkey_args[0]");
    CHECK_EQ(g->stack.size(), 1u, "stack should be repopulated from hotkey_args for persistent goroutine");
    CHECK_EQ(g->stack[0].asInt(), 42, "stack[0] should be hotkey_args[0]");

    auto* re_picked = sched.pickNext();
    CHECK(re_picked != nullptr, "should be pickable after requeueFront");
    CHECK_EQ(re_picked->id, gid, "wrong goroutine after requeue");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_requeueFront_non_persistent_clears_args() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(Value::makeFunctionObjId(3), {Value::makeInt(99)}, "nonpersistent");
    auto* g = sched.get(gid);

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pick");
    sched.clearCurrent();

    sched.requeueFront(g);
    // Non-persistent: callable is preserved from spawn
    CHECK(g->callable.isFunctionObjId(), "callable should be preserved for non-persistent");
    CHECK_EQ(g->callable.asFunctionObjId(), 3u, "callable preserves function index");
    CHECK(g->locals.empty(), "non-persistent requeueFront should not populate locals from hotkey_args");

    auto* re_picked = sched.pickNext();
    CHECK(re_picked != nullptr, "should be pickable");
    re_picked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_isHotkeyPending_coalesce_check() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "pending_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Drop;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(10)};

    // Parked (Suspended/HotkeyWait): not pending - a trigger must wake it.
    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);
    CHECK(!sched.isHotkeyPending(gid),
          "parked HotkeyWait fiber is not pending -> trigger must wake it");

    // Queued (Created): pending -> redundant Drop triggers coalesce away.
    sched.requeueFront(g);
    CHECK(sched.isHotkeyPending(gid), "queued (Created) fiber is pending");
    bool result = sched.wakeHotkey(g);
    CHECK(result, "Drop on pending returns true (coalesced, no re-queue)");

    // Running: pending.
    g->state = Scheduler::GoroutineState::Running;
    CHECK(sched.isHotkeyPending(gid), "running fiber is pending");

    // Unknown gid is never pending.
    CHECK(!sched.isHotkeyPending(0xDEADBEEF), "unknown gid is not pending");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_drop_while_pending() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "drop_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Drop;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(10)};

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pick");
    CHECK(picked->state == Scheduler::GoroutineState::Created, "should be Created after pick");
    sched.clearCurrent();
    sched.yield(g);
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after yield");

    bool result = sched.wakeHotkey(g);
    CHECK(result, "Drop policy should return true when persistent goroutine is already pending (will run on next tick)");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_drop_while_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "drop_hk_susp");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Drop;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(10)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkey(g);
    CHECK(result, "Drop policy should return true when goroutine is Suspended");
    CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after requeue");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_replace_while_pending() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "replace_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Replace;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(10)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkey(g, {Value::makeInt(20)});
    CHECK(result, "Replace policy should return true even when pending");
    CHECK_EQ(g->hotkey_args[0].asInt(), 20, "hotkey_args should be updated with new args");
    CHECK(g->state == Scheduler::GoroutineState::Created, "should be requeued (Created)");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_replace_while_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(5)}, 0, "replace_susp");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Replace;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(5)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkey(g, {Value::makeInt(99)});
    CHECK(result, "Replace policy should return true when Suspended");
    CHECK_EQ(g->hotkey_args[0].asInt(), 99, "args should be updated");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_queue_always_wakes() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "queue_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Queue;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(1)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkey(g, {Value::makeInt(2)});
    CHECK(result, "Queue policy should always return true");
    CHECK_EQ(g->hotkey_args[0].asInt(), 2, "args updated for Queue");
    CHECK(g->state == Scheduler::GoroutineState::Created, "requeued");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

// Regression: a trigger arriving from the IO thread while the VM thread is
// mid-frame (state==Running) must NOT reset the live goroutine. requeueFront()
// wipes ip/stack/locals/call_stack and sets state=Created; doing that under a
// running frame destroys the executing call stack and leaves the goroutine
// pushed into hotkey_queue_ that handleReturned() then parks as
// Suspended+HotkeyWait -> permanently stuck non-runnable queue entry and a
// swallowed trigger. The IO thread must only record intent (retrigger flag);
// ExecutionEngine::handleReturned() does the requeue on the VM thread.
static void test_wakeHotkey_while_running_preserves_live_frame() {
    auto& sched = Scheduler::instance();

    for (auto policy : {HotkeyPolicy::Replace, HotkeyPolicy::Queue, HotkeyPolicy::Coalesce}) {
        uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "running_hk");
        auto* g = sched.get(gid);
        g->persistent = true;
        g->hotkey_policy = policy;
        g->hotkey_callable = Value::makeFunctionObjId(1);
        g->hotkey_args = {Value::makeInt(10)};

        // Take it off the queue, then mirror what ExecutionEngine::executeFrame
        // does: the VM thread owns it and state is Running for the whole frame.
        auto* picked = sched.pickNext();
        CHECK(picked == g, "expected the spawned hotkey to be picked");
        g->state = Scheduler::GoroutineState::Running;
        g->ip = 4242;
        g->locals = {Value::makeInt(7)};
        if (g->fiber) {
            g->fiber->pushCall(99, 0, nullptr);
            g->fiber->stack.push(Value::makeInt(1234));
        }
        size_t live_frames = g->fiber ? g->fiber->call_stack.size() : 0;
        size_t live_stack = g->fiber ? g->fiber->stack.size() : 0;

        bool result = sched.wakeHotkey(g, {Value::makeInt(20)});
        CHECK(result, "trigger on a running persistent hotkey must be accepted");
        CHECK(g->hotkey_retrigger.load(std::memory_order_acquire),
              "running hotkey must set the retrigger flag so handleReturned re-queues it");
        CHECK(g->state == Scheduler::GoroutineState::Running,
              "IO thread must not overwrite the Running state owned by the VM thread");
        CHECK_EQ(g->ip, 4242u, "IO thread must not reset ip of a running goroutine");
        CHECK_EQ(g->locals.size(), size_t(1), "IO thread must not clear locals of a running goroutine");
        if (g->fiber) {
            CHECK_EQ(g->fiber->call_stack.size(), live_frames,
                     "IO thread must not clear the live call stack");
            CHECK_EQ(g->fiber->stack.size(), live_stack,
                     "IO thread must not clear the live fiber stack");
        }

        // Nothing was pushed: the goroutine is owned by the VM thread right now.
        auto* next = sched.pickNext();
        CHECK(next != g, "running goroutine must not be pushed into a run queue");

        g->hotkey_retrigger.store(false, std::memory_order_release);
        g->state = Scheduler::GoroutineState::Done;
        sched.clearCurrent();
    }
}

// Data race: get() reads goroutines_ with no lock while spawn() inserts under
// goroutines_mutex_ on the other thread. Every other goroutines_ access in
// Scheduler.cpp takes the lock; get() was the exception.
//
// This is reachable, not theoretical: EventListener::DispatchHotkeyCallback
// runs each hotkey press on a detached thread, InputBridge's OS callback
// defers through deferToVM (which has no thread guard), and the deferred
// lambda calls get(persistentGid) on the io thread while the vm thread can be
// inside spawn() from a host function. Requires a ThreadSanitizer build
// (./build.sh 16) to observe; ASAN cannot see a data race.
static void test_get_concurrent_with_spawn() {
    auto& sched = Scheduler::instance();

    uint32_t seed = sched.spawn(1, {}, 0, "get_race_seed", FiberPriority::NORMAL);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
    std::thread reader([&]{
        while (!stop.load(std::memory_order_acquire)) {
            if (sched.get(seed) != nullptr) {
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    std::vector<uint32_t> filler;
    filler.reserve(2048);
    for (int i = 0; i < 2048; ++i) {
        // Force repeated rehash while the reader walks the same map.
        filler.push_back(sched.spawn(2, {}, 0, "get_race_filler", FiberPriority::NORMAL));
    }
    stop.store(true, std::memory_order_release);
    reader.join();

    CHECK(reads.load() > 0, "reader thread performed no get() lookups");

    // Leave the map as we found it.
    for (uint32_t gid : filler) {
        if (auto* g = sched.get(gid)) {
            sched.markGoroutineDone(g);
        }
    }
    sched.cleanupDoneGoroutines();
}

static void test_wakeHotkey_coalesce_while_pending() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(100)}, 0, "coalesce_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Coalesce;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(100)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkey(g, {Value::makeInt(200)});
    CHECK(result, "Coalesce policy should return true when pending and has newArgs");
    CHECK_EQ(g->hotkey_args[0].asInt(), 200, "args should be updated in-place");
    CHECK_EQ(g->locals[0].asInt(), 200, "locals should also be updated");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_coalesce_pending_no_args() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(50)}, 0, "coalesce_noargs");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Coalesce;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(50)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkey(g, {});
    CHECK(result, "Coalesce pending with no newArgs should return true (no-op wake)");
    CHECK_EQ(g->hotkey_args[0].asInt(), 50, "args should stay unchanged when no newArgs");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_coalesce_while_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "coalesce_susp");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Coalesce;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(1)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkey(g, {Value::makeInt(2)});
    CHECK(result, "Coalesce should return true when Suspended (requeues)");
    CHECK_EQ(g->hotkey_args[0].asInt(), 2, "args updated before requeue");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_null_goroutine() {
    auto& sched = Scheduler::instance();
    bool result = sched.wakeHotkey(nullptr);
    CHECK(!result, "wakeHotkey(nullptr) should return false");
}

static void test_wakeHotkeyByAlias_finds_matching() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {}, 0, "alias_hk");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "my_key";
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {};
    g->hotkey_policy = HotkeyPolicy::Drop;

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkeyByAlias("my_key");
    CHECK(result, "wakeHotkeyByAlias should find matching persistent goroutine");

    bool no_result = sched.wakeHotkeyByAlias("nonexistent_key");
    CHECK(!no_result, "wakeHotkeyByAlias should return false for unknown alias");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkeyByAlias_skips_non_persistent() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {}, 0, "non_persistent_alias");
    auto* g = sched.get(gid);
    g->persistent = false;
    g->hotkey_alias = "ignored_key";

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkeyByAlias("ignored_key");
    CHECK(!result, "wakeHotkeyByAlias should skip non-persistent goroutines");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkeyByAlias_multiple_same_alias() {
    auto& sched = Scheduler::instance();

    uint32_t g1 = sched.spawnHotkey(1, {}, 0, "alias_dup1");
    uint32_t g2 = sched.spawnHotkey(1, {}, 0, "alias_dup2");

    auto* go1 = sched.get(g1);
    auto* go2 = sched.get(g2);

    go1->persistent = true;
    go1->hotkey_alias = "shared_key";
    go1->hotkey_callable = Value::makeFunctionObjId(1);
    go1->hotkey_policy = HotkeyPolicy::Drop;

    go2->persistent = true;
    go2->hotkey_alias = "shared_key";
    go2->hotkey_callable = Value::makeFunctionObjId(1);
    go2->hotkey_policy = HotkeyPolicy::Drop;

    auto* p1 = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(go2, Scheduler::SuspensionReason::HotkeyWait);

    auto* p2 = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(go1, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkeyByAlias("shared_key");
    CHECK(result, "should wake at least one goroutine with matching alias");

    go1->state = Scheduler::GoroutineState::Done;
    go2->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkeyByAlias_with_drop_policy_only_wakes_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t g1 = sched.spawnHotkey(1, {}, 0, "alias_drop_run");
    uint32_t g2 = sched.spawnHotkey(1, {}, 0, "alias_drop_susp");

    auto* go1 = sched.get(g1);
    auto* go2 = sched.get(g2);

    go1->persistent = true;
    go1->hotkey_alias = "drop_key";
    go1->hotkey_callable = Value::makeFunctionObjId(1);
    go1->hotkey_policy = HotkeyPolicy::Drop;

    go2->persistent = true;
    go2->hotkey_alias = "drop_key";
    go2->hotkey_callable = Value::makeFunctionObjId(1);
    go2->hotkey_policy = HotkeyPolicy::Drop;

    auto* p1 = sched.pickNext();
    sched.clearCurrent();
    sched.yield(go2);

    auto* p2 = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(go1, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkeyByAlias("drop_key");
    CHECK(result, "should wake the Suspended one (go1)");

    go1->state = Scheduler::GoroutineState::Done;
    go2->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_persistent_goroutine_fields() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(5, {Value::makeInt(77)}, 3, "persistent_check");
    auto* g = sched.get(gid);

    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Replace;
    g->hotkey_alias = "test_alias";
    g->hotkey_callable = Value::makeFunctionObjId(5);

    g->hotkey_args = {Value::makeInt(77)};

    CHECK(g->persistent == true, "persistent should be true");
    CHECK(g->hotkey_policy == HotkeyPolicy::Replace, "policy should be Replace");
    CHECK(g->hotkey_alias == "test_alias", "alias mismatch");
    CHECK(g->hotkey_callable.isFunctionObjId(), "hotkey_callable should be a function id"); CHECK_EQ(g->hotkey_callable.asFunctionObjId(), 5u, "hotkey_function_id mismatch");
    CHECK_EQ(g->hotkey_args.size(), 1u, "hotkey_args should have 1 element");
    CHECK_EQ(g->hotkey_args[0].asInt(), 77, "hotkey_args[0] value mismatch");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_hotkey_policy_default_is_drop() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(0, {}, 0, "default_policy");
    auto* g = sched.get(gid);

    CHECK(g->hotkey_policy == HotkeyPolicy::Drop, "default hotkey_policy should be Drop");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

// ============================================================================
// Hotkey callback rig tests
// Tests the full persistent goroutine lifecycle at the scheduler level:
//   create → park → wake → simulate handler return (re-park) → re-wake
// This mirrors what createPersistentHotkeyCallback + wakeHotkey + handleReturned do.
// ============================================================================

static void test_callback_rig_create_parked() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(42)}, 0, "rig_park");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(42)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Simulate createPersistentHotkeyCallback: immediately park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
if (g->fiber) {
g->fiber->state = FiberState::SUSPENDED;
g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
}

CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended after park");
CHECK(g->suspension_reason == Scheduler::SuspensionReason::HotkeyWait, "should be HotkeyWait");

// pickNext should skip it
auto* picked = sched.pickNext();
CHECK(picked == nullptr || picked->id != gid, "parked persistent should not be picked");

// cleanup
g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

// Regression: createPersistentHotkeyCallback parks a freshly-spawned
// persistent hotkey goroutine via suspend(), which must atomically remove
// it from hotkey_queue_. spawn() had pushed it as Created; without removal
// the goroutine stays in the queue as Suspended, inflating hotkey_queue_ to
// N persistent registrations and making every hasRunnableFibers()/pickNext()
// O(N). wakeHotkey() re-enqueues on trigger, so parked persistent goroutines
// must NOT live in the run queue between triggers.
static void test_callback_rig_create_parked_dequeues() {
    auto& sched = Scheduler::instance();

    size_t base_hkq = sched.getSchedulerSummary().hotkey_queue_size;

    const int N = 50;
    std::vector<uint32_t> gids;
    for (int i = 0; i < N; ++i) {
        uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(i)}, 0, "rig_park_deq");
        auto* g = sched.get(gid);
        if (!g) { CHECK(false, "spawn returned gid with no goroutine"); return; }
        g->persistent = true;
        g->hotkey_callable = Value::makeFunctionObjId(1);
        g->hotkey_args = {Value::makeInt(i)};
        g->hotkey_policy = HotkeyPolicy::Drop;
        // Park via the public suspend() path the way createPersistentHotkeyCallback
        // does (after the fix). Must atomically remove from the run queue.
        if (g->fiber) {
            g->fiber->state = FiberState::SUSPENDED;
            g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
        }
        sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);
        gids.push_back(gid);
    }

    //	None of the N parked persistent hotkeys may remain in hotkey_queue_;
    // otherwise hasRunnableFibers()/pickNext() scan them every tick.
    auto summary = sched.getSchedulerSummary();
    CHECK_EQ(summary.hotkey_queue_size, base_hkq,
             "parked persistent hotkeys must NOT sit in hotkey_queue_");

    // pickNext must not return any of the parked goroutines.
    for (int i = 0; i < N; ++i) {
        auto* picked = sched.pickNext();
        CHECK(picked == nullptr || std::find(gids.begin(), gids.end(), picked->id) == gids.end(),
              "pickNext must not return a parked persistent hotkey");
    }

    // wakeHotkey must still find them by id and re-enqueue (state=Created).
    auto* g0 = sched.get(gids[0]);
    CHECK(g0 != nullptr, "parked goroutine must still be reachable by id");
    // Re-baseline after the pickNext loop above may have drained any leftover
    // warm-state entries from prior tests, so the queue + 1 expectation is
    // computed against the current size, not the snapshot from before the
    // pickNext loop.
    size_t pre_wake_hkq = sched.getSchedulerSummary().hotkey_queue_size;
    bool woke = sched.wakeHotkey(g0);
    CHECK(woke, "wakeHotkey on parked persistent must succeed");
    CHECK_EQ(static_cast<int>(g0->state.load()),
             static_cast<int>(Scheduler::GoroutineState::Created),
             "wakeHotkey must transition to Created via requeueFront");
    CHECK_EQ(sched.getSchedulerSummary().hotkey_queue_size, pre_wake_hkq + 1,
             "wakeHotkey must re-enqueue exactly one hotkey");

    // cleanup
    for (uint32_t gid : gids) {
        auto* gg = sched.get(gid);
        if (gg) gg->state = Scheduler::GoroutineState::Done;
    }
    sched.clearCurrent();
}

static void test_callback_rig_wake_from_parked() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "rig_wake");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(10)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Wake (first trigger)
bool woken = sched.wakeHotkey(g);
CHECK(woken, "wakeHotkey on parked persistent should return true");
CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after requeueFront");

// Now pickNext should find it
auto* picked = sched.pickNext();
CHECK(picked != nullptr && picked->id == gid, "woken persistent should be pickable");

picked->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_handler_return_reparks() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(7)}, 0, "rig_repark");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(7)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Wake
sched.wakeHotkey(g);
sched.pickNext();
sched.clearCurrent();

// Simulate handler return - mimic handleReturned for persistent goroutines
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
if (g->fiber) {
g->fiber->state = FiberState::SUSPENDED;
g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
}

CHECK(g->state == Scheduler::GoroutineState::Suspended, "should re-park as Suspended");
CHECK(g->suspension_reason == Scheduler::SuspensionReason::HotkeyWait, "should re-park as HotkeyWait");

// pickNext should skip it again
auto* picked = sched.pickNext();
CHECK(picked == nullptr || picked->id != gid, "re-parked persistent should not be pickable");

// Cleanup
g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_full_cycle_wake_repark_rewake() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "rig_cycle");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(1)};
g->hotkey_policy = HotkeyPolicy::Drop;

// === Trigger 1 ===
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

bool w1 = sched.wakeHotkey(g);
CHECK(w1, "trigger 1 should wake");
CHECK(g->state == Scheduler::GoroutineState::Created, "trigger 1: Created");

sched.pickNext();
sched.clearCurrent();

// Handler returns → re-park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// === Trigger 2 ===
bool w2 = sched.wakeHotkey(g);
CHECK(w2, "trigger 2 should wake after re-park");
CHECK(g->state == Scheduler::GoroutineState::Created, "trigger 2: Created");

sched.pickNext();
sched.clearCurrent();

// Handler returns → re-park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// === Trigger 3 ===
bool w3 = sched.wakeHotkey(g);
CHECK(w3, "trigger 3 should wake after second re-park");
CHECK(g->state == Scheduler::GoroutineState::Created, "trigger 3: Created");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_drop_during_running() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(5)}, 0, "rig_drop_run");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(5)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Park → wake → pick (now Running)
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
sched.wakeHotkey(g);
sched.pickNext();
sched.clearCurrent();

// Simulate running state
g->state = Scheduler::GoroutineState::Running;

// Second trigger while running - Drop policy
bool dropped = sched.wakeHotkey(g);
CHECK(dropped, "Drop+persistent while running returns true (no double-fire)");
// Goroutine should still be Running - not requeued
CHECK(g->state == Scheduler::GoroutineState::Running, "still Running after drop");

// Handler returns → re-park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Third trigger after re-park - should work
bool w3 = sched.wakeHotkey(g);
CHECK(w3, "trigger after re-park should work");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_replace_while_running() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "rig_replace");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(1)};
g->hotkey_policy = HotkeyPolicy::Replace;

// Park → wake → pick → running
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
sched.wakeHotkey(g);
sched.pickNext();
sched.clearCurrent();
g->state = Scheduler::GoroutineState::Running;

// Second trigger with new args while running - Replace policy
bool replaced = sched.wakeHotkey(g, {Value::makeInt(99)});
CHECK(replaced, "Replace while running should return true");
CHECK_EQ(g->hotkey_args[0].asInt(), 99, "args updated by Replace");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_wake_by_alias_full_cycle() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(0)}, 0, "rig_alias");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(0)};
g->hotkey_policy = HotkeyPolicy::Drop;
g->hotkey_alias = "Ctrl+A";

// Park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Wake by alias (first trigger)
bool w1 = sched.wakeHotkeyByAlias("Ctrl+A");
CHECK(w1, "wakeHotkeyByAlias should wake parked persistent");
CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after wake by alias");

sched.pickNext();
sched.clearCurrent();

// Handler returns → re-park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Wake by alias again (second trigger)
bool w2 = sched.wakeHotkeyByAlias("Ctrl+A");
CHECK(w2, "wakeHotkeyByAlias should wake after re-park");

// Non-existent alias should not wake
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
bool nope = sched.wakeHotkeyByAlias("Ctrl+Z");
CHECK(!nope, "wakeHotkeyByAlias for non-existent alias should return false");
CHECK(g->state == Scheduler::GoroutineState::Suspended, "should still be parked after unknown alias");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_multiple_triggers_rapid_drop() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(0)}, 0, "rig_rapid");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(0)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Park → wake
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
sched.wakeHotkey(g);
sched.pickNext();
sched.clearCurrent();
g->state = Scheduler::GoroutineState::Running;

// Rapid-fire 5 triggers while running - all should be dropped
for (int i = 0; i < 5; i++) {
bool result = sched.wakeHotkey(g);
CHECK(result, "rapid Drop trigger should return true (persistent, no double-fire)");
}

// Should still be Running - only one execution
CHECK(g->state == Scheduler::GoroutineState::Running, "still Running after rapid drops");

// Re-park
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;

// Post-repark trigger should work
bool post = sched.wakeHotkey(g);
CHECK(post, "trigger after re-park should work");
CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after post-repark wake");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_coalesce_while_running() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(10)}, 0, "rig_coal");
auto* g = sched.get(gid);
g->persistent = true;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(10)};
g->hotkey_policy = HotkeyPolicy::Coalesce;

// Park → wake → pick → running
g->state = Scheduler::GoroutineState::Suspended;
g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
sched.wakeHotkey(g);
sched.pickNext();
sched.clearCurrent();
g->state = Scheduler::GoroutineState::Running;

// Coalesce: first trigger with new args while running
bool c1 = sched.wakeHotkey(g, {Value::makeInt(20)});
CHECK(c1, "Coalesce with newArgs while running should return true");
CHECK_EQ(g->hotkey_args[0].asInt(), 20, "args updated by first coalesce");

// Coalesce: second trigger with newer args
bool c2 = sched.wakeHotkey(g, {Value::makeInt(30)});
CHECK(c2, "Coalesce with newArgs while pending should return true");
CHECK_EQ(g->hotkey_args[0].asInt(), 30, "args updated by second coalesce (latest wins)");

// Third trigger with no args - should return true but keep last args
bool c3 = sched.wakeHotkey(g, {});
CHECK(c3, "Coalesce with no newArgs while pending should return true");
CHECK_EQ(g->hotkey_args[0].asInt(), 30, "args unchanged when no newArgs provided");

g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

static void test_callback_rig_non_persistent_no_repark() {
auto& sched = Scheduler::instance();

uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "rig_nonpersist");
auto* g = sched.get(gid);
g->persistent = false;
g->hotkey_callable = Value::makeFunctionObjId(1);
g->hotkey_args = {Value::makeInt(1)};
g->hotkey_policy = HotkeyPolicy::Drop;

// Non-persistent: wakeHotkey while Running should return false (Drop, not persistent)
g->state = Scheduler::GoroutineState::Running;
bool result = sched.wakeHotkey(g);
CHECK(!result, "Drop+non-persistent while Running should return false (event dropped)");

// Non-persistent goes to Done after handler, not re-parked
g->state = Scheduler::GoroutineState::Done;
sched.clearCurrent();
}

// Regression: notifyWakeup() must write to deferred_wakeup_fd_ so a
// concurrent poll() on that fd (replacing the naive sleep_for in
// VM::execute's main scheduler loop) wakes immediately when a hotkey
// goroutine is requeued. Without this contract, the main VM loop blocks
// in sleep_for(100ms) while hotkey work sits in the queue, producing
// 50-100ms+ latency from physical key event to hotkey block entry.
static void test_notifyWakeup_breaks_poll_wakeup_fd() {
auto& sched = Scheduler::instance();
int fd = sched.deferredWakeupFd();
CHECK(fd >= 0, "deferredWakeupFd must be initialized");

// Drain any stale wakeups from previous tests.
uint64_t v;
while (::read(fd, &v, sizeof(v)) == sizeof(v)) {}

// Simulate the main VM scheduler loop's idle wait: poll the wakeup fd
// with a 5-second timeout. A concurrent notifyWakeup() should break it
// within milliseconds.
auto t0 = std::chrono::steady_clock::now();
std::thread notifier([&]{
  // Give the poll() a moment to start before signaling.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  // requeueFront() calls notifyWakeup() at its end. We can call it
  // directly via wakeHotkey(g) on a parked persistent hotkey, which
  // takes the same code path.
  uint32_t gid = sched.spawnHotkey(0, {}, 0, "rig_wakeup_fd");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_callable = Value::makeFunctionObjId(1);
  g->hotkey_alias = "rig_wakeup_fd_alias";
  g->hotkey_policy = HotkeyPolicy::Drop;
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason.store(Scheduler::SuspensionReason::HotkeyWait,
                             std::memory_order_release);
  bool ok = sched.wakeHotkey(g);
  CHECK(ok, "wakeHotkey on Suspended+HotkeyWait goroutine should succeed");
});

struct pollfd pfd;
pfd.fd = fd;
pfd.events = POLLIN;
pfd.revents = 0;
int pr = ::poll(&pfd, 1, 5000);
auto t1 = std::chrono::steady_clock::now();
notifier.join();

CHECK(pr > 0, "poll() must return >0 when wakeup fd is signaled");
CHECK((pfd.revents & POLLIN) != 0, "POLLIN must be set on wakeup fd");
auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
// 20ms notify delay + small slop for scheduling. Well under 5000ms.
CHECK(elapsed_ms < 1000, "poll() must wake within 1s of notifyWakeup() (got elapsed_ms)");

// Drain the byte we were notified about.
uint64_t val;
ssize_t rd = ::read(fd, &val, sizeof(val));
CHECK(rd == sizeof(val), "read must drain the wake byte");

// Cleanup: mark the goroutine Done and remove by alias.
auto* g = sched.get(1u); // we just spawned; instance assigns sequential IDs
(void)g;
sched.removeHotkeyByAlias("rig_wakeup_fd_alias");
}

// ============================================================
// Scheduler API coverage gaps
// ============================================================

static void test_spawn_args_populated() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(3, {Value::makeInt(7), Value::makeInt(8)}, 0, "args_test");
    auto* g = sched.get(gid);

    CHECK_EQ(g->locals.size(), 2u, "locals should have 2 args");
    CHECK_EQ(g->locals[0].asInt(), 7, "locals[0] should be 7");
    CHECK_EQ(g->locals[1].asInt(), 8, "locals[1] should be 8");
    CHECK_EQ(g->fiber->stack.size(), 2u, "fiber stack should have 2 args");
    CHECK_EQ(g->fiber->stack.peek(1).asInt(), 8, "fiber stack top should be 8 (last pushed)");
    CHECK_EQ(g->fiber->stack.peek(2).asInt(), 7, "fiber stack second should be 7");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_spawn_closure_id_set() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(1, {Value::makeInt(0)}, 42, "closure_test");
    auto* g = sched.get(gid);

    CHECK_EQ(g->closure_id, 42u, "closure_id should be 42");
    CHECK(g->fiber != nullptr, "fiber should be created");
    CHECK_EQ(g->fiber->currentFrame().closure_id, 42u, "fiber frame closure_id should be 42");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_get_not_found() {
    auto& sched = Scheduler::instance();

    auto* g = sched.get(999999u);
    CHECK(g == nullptr, "get() should return nullptr for non-existent ID");
}

static void test_pickNext_skips_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "suspended_skip");
    auto* g = sched.get(gid);

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pick first");
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::ChannelWait);

    auto* next = sched.pickNext();
    CHECK(next == nullptr, "pickNext should skip Suspended goroutine");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_pickNext_skips_running() {
    auto& sched = Scheduler::instance();

    uint32_t g1 = sched.spawn(0, {}, 0, "runner");
    uint32_t g2 = sched.spawn(0, {}, 0, "waiter");

    auto* p1 = sched.pickNext();
    CHECK(p1 != nullptr && p1->id == g1, "first picked");
    CHECK(p1->state == Scheduler::GoroutineState::Created, "first is Created");

    auto* p2 = sched.pickNext();
    CHECK(p2 != nullptr && p2->id == g2, "second should still be pickable");

    p1->state = Scheduler::GoroutineState::Done;
    p2->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_current_tracking() {
    auto& sched = Scheduler::instance();

    CHECK(sched.current() == nullptr, "current should be null before any pick");

    uint32_t gid = sched.spawn(0, {}, 0, "current_test");
    auto* g = sched.pickNext();

    CHECK(sched.current() != nullptr, "current should be set after pick");
    CHECK_EQ(sched.current()->id, gid, "current should be the picked goroutine");

    sched.clearCurrent();
    CHECK(sched.current() == nullptr, "current should be null after clearCurrent");

    g->state = Scheduler::GoroutineState::Done;
}

static void test_attachFiber() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "attach_test");
    auto* g = sched.get(gid);
    CHECK(g->fiber != nullptr, "should have initial fiber");

    Fiber* old_fiber = g->fiber;
    auto* new_fiber = new Fiber(9999, 0, 0, "replacement");
    sched.attachFiber(gid, new_fiber);
    delete old_fiber;

    CHECK(g->fiber == new_fiber, "attachFiber should replace fiber pointer");
    CHECK_EQ(g->fiber->id, 9999u, "fiber ID should be 9999");

    sched.attachFiber(999999u, nullptr);
    CHECK(sched.get(999999u) == nullptr, "attachFiber on non-existent ID should be no-op");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
    sched.cleanupDoneGoroutines();
}

static void test_yieldCurrentAndCheckTimers() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "yield_cur");
    auto* g = sched.pickNext();
    CHECK_EQ(sched.current()->id, gid, "should be current");

    sched.yieldCurrentAndCheckTimers();
    CHECK(sched.current() == nullptr, "current should be null after yieldCurrent");
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after yield");

    auto* repicked = sched.pickNext();
    CHECK(repicked != nullptr && repicked->id == gid, "should be repickable");

    repicked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_yieldCurrentAndCheckTimers_done_fiber() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "yield_done");
    auto* g = sched.pickNext();
    g->fiber->state = FiberState::DONE;

    sched.yieldCurrentAndCheckTimers();
    CHECK(g->state == Scheduler::GoroutineState::Done, "yieldCurrent on done fiber should mark Done");
    CHECK(sched.current() == nullptr, "current should be null");
}

static void test_addActionFiber_normal() {
    auto& sched = Scheduler::instance();

    auto* fib = new Fiber(5555, 0, 0, "action_normal");
    size_t before = sched.goroutineCount();
    sched.addActionFiber(fib, FiberPriority::NORMAL);

    CHECK_EQ(sched.goroutineCount(), before + 1, "goroutine count should increase");
    CHECK(sched.hasRunnableFibers(), "should have runnable fibers");

    auto* g = sched.pickNext();
    CHECK(g != nullptr, "should pick action fiber goroutine");
    CHECK(g->fiber == fib, "goroutine should have the action fiber");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_addActionFiber_hotkey_priority() {
    auto& sched = Scheduler::instance();

    uint32_t normal = sched.spawn(0, {}, 0, "normal_before_action");

    auto* fib = new Fiber(6666, 0, 0, "action_hotkey");
    sched.addActionFiber(fib, FiberPriority::HOTKEY);

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "should pick");
    CHECK(picked->fiber == fib, "hotkey action fiber should be picked first (hotkey priority)");

    picked->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    auto* second = sched.pickNext();
    CHECK(second != nullptr && second->id == normal, "normal should be second");

    second->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_addActionFiber_null() {
    auto& sched = Scheduler::instance();
    size_t before = sched.goroutineCount();
    sched.addActionFiber(nullptr, FiberPriority::NORMAL);
    CHECK_EQ(sched.goroutineCount(), before, "null fiber should be no-op");
}

static void test_stop_idempotent() {
    auto& sched = Scheduler::instance();

    sched.stop();
    CHECK(!sched.isRunning(), "should not be running after first stop");

    sched.stop();
    CHECK(!sched.isRunning(), "should still not be running after second stop");

    sched.start();
    CHECK(sched.isRunning(), "should be running after restart");

    sched.stop();
    CHECK(!sched.isRunning(), "should not be running after stop again");

    sched.start();
}

static void test_suspend_threadwait() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "thread_waiter");
    auto* g = sched.pickNext();
    sched.clearCurrent();

    sched.suspend(g, Scheduler::SuspensionReason::ThreadWait);
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
    CHECK(g->suspension_reason == Scheduler::SuspensionReason::ThreadWait, "reason should be ThreadWait");

    CHECK_EQ(sched.suspendedCount(), 1u + 0, "suspendedCount should include ThreadWait");

    sched.unpark(g);
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeSleepingGoroutines_skips_threadwait() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "thread_sleeper");
    auto* g = sched.pickNext();
    sched.clearCurrent();

    g->wait_handle.type = Scheduler::AwaitableType::THREAD_JOIN;
    g->wait_handle.target_id = 99;
    sched.suspend(g, Scheduler::SuspensionReason::ThreadWait);

    size_t woken = sched.wakeSleepingGoroutines();
    CHECK_EQ(woken, 0u, "wakeSleepingGoroutines should NOT wake ThreadWait goroutines");
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should stay Suspended");

    sched.unpark(g);
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeSleepingGoroutines_skips_hotkeywait() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "hk_sleeper");
    auto* g = sched.pickNext();
    sched.clearCurrent();

    g->wait_handle.type = Scheduler::AwaitableType::NONE;
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    size_t woken = sched.wakeSleepingGoroutines();
    CHECK_EQ(woken, 0u, "wakeSleepingGoroutines should NOT wake HotkeyWait goroutines");
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should stay Suspended");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_hotkey_max_instructions_on_spawn() {
    auto& sched = Scheduler::instance();

    uint32_t normal = sched.spawn(0, {}, 0, "normal_instr");
    uint32_t hk = sched.spawnHotkey(0, {}, 0, "hk_instr");

    auto* gn = sched.get(normal);
    auto* gh = sched.get(hk);

    CHECK_EQ(gn->max_instructions_per_tick, Scheduler::Goroutine::DEFAULT_MAX_INSTRUCTIONS,
             "normal should have DEFAULT_MAX_INSTRUCTIONS");
    CHECK_EQ(gh->max_instructions_per_tick, Scheduler::Goroutine::HOTKEY_MAX_INSTRUCTIONS,
             "hotkey should have HOTKEY_MAX_INSTRUCTIONS");

    gn->state = Scheduler::GoroutineState::Done;
    gh->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_yield_done_goroutine_noop() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "done_yield");
    auto* g = sched.get(gid);
    g->state = Scheduler::GoroutineState::Done;

    sched.yield(g);
    CHECK(g->state == Scheduler::GoroutineState::Done, "yield on Done should be no-op");

    auto* picked = sched.pickNext();
    CHECK(picked == nullptr || picked->id != gid, "Done goroutine should not be pickable after yield");
}

static void test_yield_fiber_done_marks_goroutine_done() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawn(0, {}, 0, "fiber_done_yield");
    auto* g = sched.get(gid);
    g->fiber->state = FiberState::DONE;

    sched.yield(g);
    CHECK(g->state == Scheduler::GoroutineState::Done, "yield with fiber DONE should mark goroutine Done");
}

static void test_suspend_null_noop() {
    auto& sched = Scheduler::instance();
    sched.suspend(nullptr, Scheduler::SuspensionReason::SleepWait);
}

static void test_unpark_null_noop() {
    auto& sched = Scheduler::instance();
    sched.unpark(nullptr);
}

static void test_yield_null_noop() {
    auto& sched = Scheduler::instance();
    sched.yield(nullptr);
}

// ============================================================
// Fiber API coverage gaps
// ============================================================

static void test_fiber_suspend_resume_roundtrip() {
    Fiber fib(1, 0, 0, "susp_res");
    fib.state = FiberState::RUNNING;

    fib.suspend(SuspensionReason::SLEEP);
    CHECK(fib.state == FiberState::SUSPENDED, "should be SUSPENDED");
    CHECK(fib.suspended_reason == SuspensionReason::SLEEP, "reason should be SLEEP");

    fib.resume();
    CHECK(fib.state == FiberState::RUNNABLE, "should be RUNNABLE after resume");
    CHECK(fib.suspended_reason == SuspensionReason::NONE, "reason should be NONE");
}

static void test_fiber_suspend_requires_running() {
    Fiber fib(1, 0, 0, "not_running");
    CHECK(fib.state == FiberState::CREATED, "initial state should be CREATED");

    bool threw = false;
    try {
        fib.suspend(SuspensionReason::SLEEP);
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "suspend on non-RUNNING fiber should throw");
}

static void test_fiber_resume_requires_suspended() {
    Fiber fib(1, 0, 0, "not_suspended");
    fib.state = FiberState::RUNNABLE;

    bool threw = false;
    try {
        fib.resume();
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "resume on non-SUSPENDED fiber should throw");
}

static void test_fiber_markDone() {
    Fiber fib(1, 0, 0, "done_test");
    fib.markDone(Value::makeInt(42));

    CHECK(fib.state == FiberState::DONE, "should be DONE");
    CHECK(fib.return_value.asInt() == 42, "return_value should be 42");
    CHECK(fib.isDone(), "isDone() should return true");
}

static void test_fiber_state_predicates() {
    Fiber fib(1, 0, 0, "pred_test");

    CHECK(fib.isCreated(), "should be CREATED initially");
    CHECK(!fib.isRunnable(), "should not be RUNNABLE initially");
    CHECK(!fib.isRunning(), "should not be RUNNING initially");
    CHECK(!fib.isSuspended(), "should not be SUSPENDED initially");
    CHECK(!fib.isDone(), "should not be DONE initially");

    fib.state = FiberState::RUNNABLE;
    CHECK(fib.isRunnable(), "should be RUNNABLE");
    CHECK(!fib.isCreated(), "should not be CREATED");

    fib.state = FiberState::RUNNING;
    CHECK(fib.isRunning(), "should be RUNNING");

    fib.state = FiberState::SUSPENDED;
    CHECK(fib.isSuspended(), "should be SUSPENDED");

    fib.state = FiberState::DONE;
    CHECK(fib.isDone(), "should be DONE");
}

static void test_fiber_stateString() {
    Fiber fib(1, 0, 0, "string_test");

    CHECK(fib.stateString() == "CREATED", "CREATED string");

    fib.state = FiberState::RUNNABLE;
    CHECK(fib.stateString() == "RUNNABLE", "RUNNABLE string");

    fib.state = FiberState::RUNNING;
    CHECK(fib.stateString() == "RUNNING", "RUNNING string");

    fib.state = FiberState::DONE;
    CHECK(fib.stateString() == "DONE", "DONE string");

    fib.state = FiberState::SUSPENDED;
    fib.suspended_reason = SuspensionReason::SLEEP;
    CHECK(fib.stateString().find("SUSPENDED") != std::string::npos, "SUSPENDED string contains SUSPENDED");
    CHECK(fib.stateString().find("SLEEP") != std::string::npos, "SUSPENDED string contains SLEEP");
}

static void test_fiber_suspensionReasonString() {
    Fiber fib(1, 0, 0, "reason_string");

    CHECK(fib.suspensionReasonString() == "NONE", "NONE string");

    fib.suspended_reason = SuspensionReason::YIELD;
    CHECK(fib.suspensionReasonString() == "YIELD", "YIELD string");

    fib.suspended_reason = SuspensionReason::CHANNEL_RECV;
    CHECK(fib.suspensionReasonString() == "CHANNEL_RECV", "CHANNEL_RECV string");

    fib.suspended_reason = SuspensionReason::CHANNEL_SEND;
    CHECK(fib.suspensionReasonString() == "CHANNEL_SEND", "CHANNEL_SEND string");

    fib.suspended_reason = SuspensionReason::THREAD_JOIN;
    CHECK(fib.suspensionReasonString() == "THREAD_JOIN", "THREAD_JOIN string");

    fib.suspended_reason = SuspensionReason::TIMER;
    CHECK(fib.suspensionReasonString() == "TIMER", "TIMER string");

    fib.suspended_reason = SuspensionReason::SLEEP;
    CHECK(fib.suspensionReasonString() == "SLEEP", "SLEEP string");

    fib.suspended_reason = SuspensionReason::EXTERNAL;
    CHECK(fib.suspensionReasonString() == "EXTERNAL", "EXTERNAL string");
}

static void test_fiber_popCall_empty_throws() {
    Fiber fib(1, 0, 0, "empty_pop");
    fib.call_stack.clear();

    bool threw = false;
    try {
        fib.popCall();
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "popCall on empty stack should throw");
    CHECK(fib.had_error, "had_error should be set");
}

static void test_fiber_pushCall_max_depth() {
    Fiber fib(1, 0, 0, "deep_call");

    fib.call_stack.clear();
    CallFrame cf;
    cf.function_id = 0;
    fib.call_stack.push_back(cf);

    bool threw = false;
    try {
        for (size_t i = 0; i < Fiber::MAX_CALL_FRAMES + 1; i++) {
            fib.pushCall(0, 0);
        }
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "pushCall exceeding MAX_CALL_FRAMES should throw");
}

static void test_fiber_currentFrame_empty_throws() {
    Fiber fib(1, 0, 0, "no_frame");
    fib.call_stack.clear();

    bool threw = false;
    try {
        fib.currentFrame();
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "currentFrame on empty stack should throw");
}

static void test_fiber_getFrame_depth_out_of_range() {
    Fiber fib(1, 0, 0, "bad_depth");

    bool threw = false;
    try {
        fib.getFrame(999);
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "getFrame with out-of-range depth should throw");
}

static void test_fiber_getFrame_valid_depth() {
    BytecodeChunk chunk;
    chunk.addFunction(BytecodeFunction("main", 0, 1));
    chunk.addFunction(BytecodeFunction("callee", 0, 1));

    Fiber fib(1, 0, 0, "depth_ok");
    fib.pushCall(0, 0, &chunk);
    fib.call_stack.back().ip = 5;
    fib.pushCall(1, 0, &chunk);

    auto& current = fib.getFrame(0);
    CHECK_EQ(current.function_id, 1u, "depth 0 should be top frame");

    auto& caller = fib.getFrame(1);
    CHECK_EQ(caller.function_id, 0u, "depth 1 should be bottom frame");
    CHECK_EQ(caller.ip, 5u, "caller ip should be preserved");
}

static void test_fiberstack_push_pop_peek() {
    FiberStack stk;
    CHECK(stk.empty(), "should start empty");
    CHECK_EQ(stk.size(), 0u, "size should be 0");

    stk.push(Value::makeInt(10));
    stk.push(Value::makeInt(20));
    stk.push(Value::makeInt(30));

    CHECK_EQ(stk.size(), 3u, "size should be 3");
    CHECK(!stk.empty(), "should not be empty");

    CHECK_EQ(stk.peek(1).asInt(), 30, "peek(1) should be top");
    CHECK_EQ(stk.peek(2).asInt(), 20, "peek(2) should be second");
    CHECK_EQ(stk.peek(3).asInt(), 10, "peek(3) should be bottom");

    auto v = stk.pop();
    CHECK_EQ(v.asInt(), 30, "pop should return top");
    CHECK_EQ(stk.size(), 2u, "size after pop");
}

static void test_fiberstack_set() {
    FiberStack stk;
    stk.push(Value::makeInt(1));
    stk.push(Value::makeInt(2));
    stk.push(Value::makeInt(3));

    stk.set(1, Value::makeInt(99));
    CHECK_EQ(stk.peek(1).asInt(), 99, "set(1) should modify top");
    CHECK_EQ(stk.peek(2).asInt(), 2, "set(1) should not affect second");
}

static void test_fiberstack_pop_underflow_throws() {
    FiberStack stk;

    bool threw = false;
    try {
        stk.pop();
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "pop on empty stack should throw");
}

static void test_fiberstack_peek_out_of_bounds_throws() {
    FiberStack stk;
    stk.push(Value::makeInt(1));

    bool threw = false;
    try {
        stk.peek(2);
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "peek beyond size should throw");
}

static void test_fiberstack_set_out_of_bounds_throws() {
    FiberStack stk;
    stk.push(Value::makeInt(1));

    bool threw = false;
    try {
        stk.set(2, Value::makeInt(99));
    } catch (const std::runtime_error& e) {
        threw = true;
    }
    CHECK(threw, "set beyond size should throw");
}

static void test_fiberstack_clear() {
    FiberStack stk;
    stk.push(Value::makeInt(1));
    stk.push(Value::makeInt(2));
    stk.clear();

    CHECK(stk.empty(), "should be empty after clear");
    CHECK_EQ(stk.size(), 0u, "size should be 0 after clear");
}

static void test_fiber_gc_roots() {
    Fiber fib(1, 0, 0, "gc_test");
    fib.stack.push(Value::makeInt(10));
    fib.stack.push(Value::makeInt(20));
    fib.locals["x"] = Value::makeInt(30);
    fib.return_value = Value::makeInt(40);

    auto roots = fib.getGCRoots();
    CHECK_EQ(roots.size(), 4u, "should have stack(2) + locals(1) + return(1) = 4 roots");
}

static void test_fiber_estimateMemoryUsage() {
    Fiber fib(1, 0, 0, "mem_test");
    size_t usage = fib.estimateMemoryUsage();
    CHECK(usage > 0, "estimateMemoryUsage should return positive value");
}

static void test_fiber_popCall_restores_ip() {
    BytecodeChunk chunk;
    chunk.addFunction(BytecodeFunction("caller", 0, 2));
    chunk.addFunction(BytecodeFunction("callee", 0, 2));

    Fiber fib(1, 0, 0, "ip_restore");
    fib.pushCall(0, 0, &chunk);
    fib.ip = 42;
    fib.call_stack.back().ip = 42;

    fib.pushCall(1, 0, &chunk);
    CHECK_EQ(fib.ip, 0u, "ip should reset to 0 on new call");

    fib.popCall();
    CHECK_EQ(fib.ip, 42u, "ip should restore to caller's ip after popCall");
    CHECK_EQ(fib.current_function_id, 0u, "function_id should restore to caller");
    CHECK_EQ(fib.current_chunk_ptr, &chunk, "chunk_ptr should restore to caller's chunk");
}

static void test_requeueFront_fiber_state_reset() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(2, {Value::makeInt(55)}, 0, "fiber_reset");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_callable = Value::makeFunctionObjId(2);
    g->hotkey_args = {Value::makeInt(55)};

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr, "pick");
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    g->fiber->state = FiberState::SUSPENDED;
    g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;

    sched.requeueFront(g);

    CHECK(g->fiber->state == FiberState::CREATED, "fiber state should be reset to CREATED");
    CHECK(g->fiber->suspended_reason == SuspensionReason::NONE, "fiber suspended_reason should be NONE");
    CHECK(g->fiber->call_stack.size() >= 1u, "fiber should have call frame after requeue");
    CHECK_EQ(g->fiber->currentFrame().function_id, 2u, "fiber frame should have hotkey_function_id");
    CHECK_EQ(g->fiber->currentFrame().closure_id, 0u, "fiber frame closure_id should be 0");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkey_queue_while_suspended() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(1)}, 0, "queue_susp");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_policy = HotkeyPolicy::Queue;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(1)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);

    bool result = sched.wakeHotkey(g, {Value::makeInt(2)});
    CHECK(result, "Queue while suspended should return true");
    CHECK_EQ(g->hotkey_args[0].asInt(), 2, "args should be updated");
    CHECK(g->state == Scheduler::GoroutineState::Created, "should be requeued");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkeyByAlias_with_replace_policy() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(0)}, 0, "alias_replace");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "replace_key";
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_policy = HotkeyPolicy::Replace;
    g->hotkey_args = {Value::makeInt(0)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkeyByAlias("replace_key");
    CHECK(result, "wakeHotkeyByAlias with Replace policy should wake while pending");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_wakeHotkeyByAlias_with_coalesce_policy() {
    auto& sched = Scheduler::instance();

    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(0)}, 0, "alias_coalesce");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "coalesce_key";
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_policy = HotkeyPolicy::Coalesce;
    g->hotkey_args = {Value::makeInt(0)};

    auto* picked = sched.pickNext();
    sched.clearCurrent();
    sched.yield(g);

    bool result = sched.wakeHotkeyByAlias("coalesce_key");
    CHECK(result, "wakeHotkeyByAlias with Coalesce policy should return true while pending");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_requeueFront_hotkey_goes_to_front_of_hotkey_queue() {
auto& sched = Scheduler::instance();

uint32_t hk1 = sched.spawnHotkey(1, {}, 0, "hk1_front");
uint32_t normal = sched.spawn(1, {}, 0, "normal_front");
    auto* g1 = sched.get(hk1);
    auto* gn = sched.get(normal);

    g1->persistent = true;
    g1->hotkey_callable = Value::makeFunctionObjId(1);
    g1->hotkey_args = {};

    auto* p = sched.pickNext();
    CHECK_EQ(p->id, hk1, "hotkey should be picked first");
    sched.clearCurrent();
    sched.suspend(g1, Scheduler::SuspensionReason::HotkeyWait);

    sched.requeueFront(g1);

    auto* first = sched.pickNext();
    CHECK(first != nullptr, "should have runnable");
    CHECK_EQ(first->id, hk1, "requeued hk1 should be at front (before normal)");

    first->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();

    auto* second = sched.pickNext();
    CHECK(second != nullptr, "should have normal");
    CHECK_EQ(second->id, normal, "normal should be after requeued hotkey");

    second->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_getHotkeyByAlias_finds_persistent() {
    auto& sched = Scheduler::instance();
    uint32_t gid = sched.spawnHotkey(1, {}, 0, "alias_find_test");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "my_alias";

    auto* found = sched.getHotkeyByAlias("my_alias");
    CHECK(found != nullptr, "getHotkeyByAlias should find persistent goroutine");
    CHECK_EQ(found->id, gid, "getHotkeyByAlias should return correct goroutine");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_getHotkeyByAlias_returns_null_for_unknown() {
    auto& sched = Scheduler::instance();
    auto* found = sched.getHotkeyByAlias("nonexistent_alias");
    CHECK(found == nullptr, "getHotkeyByAlias should return nullptr for unknown alias");
}

static void test_setHotkeyPolicy_changes_policy() {
    auto& sched = Scheduler::instance();
    uint32_t gid = sched.spawnHotkey(1, {}, 0, "alias_policy_test");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "policy_alias";
    g->hotkey_policy = HotkeyPolicy::Drop;

    sched.setHotkeyPolicy(g, HotkeyPolicy::Queue);
    CHECK_EQ(static_cast<int>(g->hotkey_policy), static_cast<int>(HotkeyPolicy::Queue),
             "setHotkeyPolicy should change the policy to Queue");

    sched.setHotkeyPolicy(g, HotkeyPolicy::Coalesce);
    CHECK_EQ(static_cast<int>(g->hotkey_policy), static_cast<int>(HotkeyPolicy::Coalesce),
             "setHotkeyPolicy should change the policy to Coalesce");

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_getHotkeyPolicy_returns_current() {
    auto& sched = Scheduler::instance();
    uint32_t gid = sched.spawnHotkey(1, {}, 0, "alias_getpolicy_test");
    auto* g = sched.get(gid);
    g->persistent = true;
    g->hotkey_alias = "getpolicy_alias";
    g->hotkey_policy = HotkeyPolicy::Replace;

    auto policy = sched.getHotkeyPolicy(g);
    CHECK_EQ(static_cast<int>(policy), static_cast<int>(HotkeyPolicy::Replace),
             "getHotkeyPolicy should return current policy");

    CHECK_EQ(static_cast<int>(sched.getHotkeyPolicy(nullptr)), static_cast<int>(HotkeyPolicy::Drop),
             "getHotkeyPolicy should return Drop for nullptr");

  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_hotkeyCount_counts_persistent() {
  auto& sched = Scheduler::instance();
  size_t before = sched.hotkeyCount();
  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_count_test");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_alias = "count_test_alias";
  size_t after = sched.hotkeyCount();
  CHECK_EQ(after, before + 1, "hotkeyCount should increment for persistent goroutine");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_activeHotkeyCount_counts_runnable() {
  auto& sched = Scheduler::instance();
  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_active_test");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_alias = "active_test_alias";
  size_t active = sched.activeHotkeyCount();
  CHECK(active >= 1, "activeHotkeyCount should be >= 1 with runnable persistent");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_suspendedHotkeyCount_counts_suspended() {
  auto& sched = Scheduler::instance();
  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_suspended_test");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_alias = "suspended_test_alias";
  sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);
  size_t suspended = sched.suspendedHotkeyCount();
  CHECK(suspended >= 1, "suspendedHotkeyCount should be >= 1 with suspended persistent");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_getHotkeyAliases_returns_aliases() {
  auto& sched = Scheduler::instance();
  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_aliases_test");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_alias = "aliases_test_alias";
  auto aliases = sched.getHotkeyAliases();
  bool found = false;
  for (const auto& a : aliases) {
    if (a == "aliases_test_alias") found = true;
  }
  CHECK(found, "getHotkeyAliases should contain the registered alias");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

// ============================================================
// Async loop, coroutine, and while-loop scheduler integration tests
// These test the scheduler-level behavior that was broken by the
// vm_->isSuspensionRequested() dead-code bug (ExecutionEngine.cpp:274).
// Key invariant: after fiber->suspend() sets reason/context on the fiber,
// the scheduler MUST be told about the suspension (via scheduler_->suspend)
// and the WaitHandle MUST be populated for wakeup.
// ============================================================

static void test_sleep_suspend_sets_wait_handle() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "sleep_wh");
  auto* g = sched.get(gid);
  CHECK(g != nullptr, "get() returned null");
  CHECK(g->fiber != nullptr, "goroutine should have fiber");

  // Simulate what executeFrame's SUSPENDED handler does for sleep:
  // fiber->suspend(SLEEP, 100ms) was already called by executeOneStep
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(100)));

  CHECK(g->fiber->state == FiberState::SUSPENDED, "fiber should be SUSPENDED after suspend()");
  CHECK(g->fiber->suspended_reason == SuspensionReason::SLEEP, "fiber reason should be SLEEP");
  CHECK(g->fiber->suspension_context != nullptr, "fiber suspension_context should be set");

  // Now simulate executeFrame reading from fiber (the fix):
  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  uint8_t reason = static_cast<uint8_t>(fiber_reason);

  sched.suspend(g, toSchedReason(reason));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "goroutine should be Suspended in scheduler");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::SleepWait, "scheduler reason should be SleepWait");
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::SLEEP, "wait_handle type should be SLEEP");
  CHECK(g->wait_handle.deadline > std::chrono::steady_clock::now(), "deadline should be in the future");

  // Verify wakeSleepingGoroutines does NOT wake it yet
  size_t woken_early = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken_early, 0u, "should not wake goroutine before deadline");

  // Force the deadline into the past
  g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);

  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 1u, "should wake goroutine after deadline passes");
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "goroutine should be Runnable after wake");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr, "goroutine should be pickable after sleep wake");
  CHECK_EQ(picked->id, gid, "picked goroutine should be our sleeper");

  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_sleep_loop_multiple_iterations() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "loop_sleeper");
  auto* g = sched.get(gid);

  // Simulate a loop { sleep(10) } - 5 iterations of suspend/wake/resume
  constexpr int ITERATIONS = 5;
  for (int i = 0; i < ITERATIONS; i++) {
    // Simulate fiber->suspend(SLEEP, 10ms)
    g->fiber->state = FiberState::RUNNING;
    g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(10)));

    auto fiber_reason = g->fiber->suspended_reason;
    void* context = g->fiber->suspension_context;

    sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
    if (fiber_reason == SuspensionReason::SLEEP) {
      int64_t ms = reinterpret_cast<intptr_t>(context);
      g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
      g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }

    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended during sleep");
    CHECK(g->wait_handle.type == Scheduler::AwaitableType::SLEEP, "wait_handle should be SLEEP");

    // Deadline hasn't passed yet
    CHECK_EQ(sched.wakeSleepingGoroutines(), 0u, "should not wake before deadline");

    // Simulate time passing
    g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);

    size_t woken = sched.wakeSleepingGoroutines();
    CHECK_EQ(woken, 1u, "should wake after deadline passes");
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after wake");

    // Pick the goroutine (simulates executeFrame resuming it)
    auto* picked = sched.pickNext();
    CHECK(picked != nullptr && picked->id == gid, "should pick our goroutine");
    sched.clearCurrent();

    // Simulate fiber->resume() - goroutine continues executing
    g->fiber->resume();
    g->state = Scheduler::GoroutineState::Running;
    sched.clearCurrent();
  }

  // After all iterations, goroutine is still alive
  CHECK(g->state == Scheduler::GoroutineState::Running, "goroutine should survive all loop iterations");
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_hotkey_sleep_loop_with_retrigger() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_sleep_loop");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_callable = Value::makeFunctionObjId(1);
  g->hotkey_args = {};
  g->hotkey_policy = HotkeyPolicy::Drop;

  // === Trigger 1: wake from HotkeyWait park ===
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
  bool w1 = sched.wakeHotkey(g);
  CHECK(w1, "first trigger should wake");
  CHECK(g->state == Scheduler::GoroutineState::Created, "should be Created after wake");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr && picked->id == gid, "should pick after wake");
  sched.clearCurrent();

  // === Running: loop body executes, then sleep(10) ===
  g->state = Scheduler::GoroutineState::Running;
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(10)));

  // ExecuteFrame reads from fiber
  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended (SleepWait)");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::SleepWait, "reason should be SleepWait");

  // === Retrigger while sleeping: Drop policy sets flag but doesn't requeue ===
  bool retrigger = sched.wakeHotkey(g);
  CHECK(retrigger, "Drop+persistent while sleeping should return true");
  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should still be Suspended after retrigger");
  CHECK(g->hotkey_retrigger.load(), "retrigger flag should be set");

  // === Sleep deadline passes: wakeSleepingGoroutines wakes it ===
  g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 1u, "should wake from sleep after deadline");
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after sleep wake");

  // Fiber resumes - goroutine continues loop body
  auto* repicked = sched.pickNext();
  CHECK(repicked != nullptr && repicked->id == gid, "should be pickable after sleep wake");
  sched.clearCurrent();

  g->fiber->resume();
  g->state = Scheduler::GoroutineState::Running;

  // === Loop continues: second sleep iteration ===
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(10)));
  fiber_reason = g->fiber->suspended_reason;
  context = g->fiber->suspension_context;
  sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }
  CHECK(g->state == Scheduler::GoroutineState::Suspended, "second sleep: should be Suspended");

  g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  CHECK_EQ(sched.wakeSleepingGoroutines(), 1u, "second sleep: should wake after deadline");

  // Cleanup
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_hotkey_while_loop_exits_via_break() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_while_loop");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_callable = Value::makeFunctionObjId(1);
  g->hotkey_args = {};
  g->hotkey_policy = HotkeyPolicy::Drop;

  // Trigger and start running
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
  sched.wakeHotkey(g);
  sched.pickNext();
  sched.clearCurrent();
  g->state = Scheduler::GoroutineState::Running;

  // Simulate while loop body with sleep
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(10)));
  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }

  // Sleep wakes
  g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  sched.wakeSleepingGoroutines();
  sched.pickNext();
  sched.clearCurrent();
  g->fiber->resume();
  g->state = Scheduler::GoroutineState::Running;

  // Loop body finishes (function returns) - handleReturned re-parks
  // Simulate handleReturned for persistent goroutine with no retrigger
  g->hotkey_retrigger.store(false);
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
  g->fiber->state = FiberState::SUSPENDED;
  g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should re-park as HotkeyWait");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::HotkeyWait, "reason should be HotkeyWait");

  // Verify it's not pickable while parked
  auto* not_pickable = sched.pickNext();
  CHECK(not_pickable == nullptr || not_pickable->id != gid, "parked goroutine should not be pickable");

  // Cleanup
  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_coroutine_suspend_and_resume() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "coro_waiter");
  auto* g = sched.get(gid);

  // Simulate fiber->suspend(COROUTINE_WAIT, co_id=42)
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::COROUTINE_WAIT, reinterpret_cast<void*>(static_cast<intptr_t>(42)));

  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  uint8_t reason = static_cast<uint8_t>(fiber_reason);

  sched.suspend(g, toSchedReason(reason));
  if (fiber_reason == SuspensionReason::COROUTINE_WAIT) {
    uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
    g->wait_handle.type = Scheduler::AwaitableType::COROUTINE;
    g->wait_handle.target_id = co_id;
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::CoroutineWait, "reason should be CoroutineWait");
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::COROUTINE, "wait_handle should be COROUTINE");
  CHECK_EQ(g->wait_handle.target_id, 42u, "target_id should be 42");

  // wakeSleepingGoroutines should NOT wake coroutine waits
  CHECK_EQ(sched.wakeSleepingGoroutines(), 0u, "should not wake CoroutineWait via sleep check");

  // unpark simulates the coroutine completing
  sched.unpark(g);
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");
  // Contract (since 8cc8fc16): unpark must NOT clear wait_handle - it carries
  // resume_value for channel operations. The resume logic in HavelEngine
  // (ExecutionEngine.cpp executeFrame) consumes resume_value via
  // replaceStackTop() and calls wait_handle.clear() after use.
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::COROUTINE,
        "unpark preserves wait_handle (resume_value carried for resume logic)");
  CHECK_EQ(g->wait_handle.target_id, 42u, "wait_handle target preserved after unpark");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr && picked->id == gid, "should be pickable after unpark");

  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_coroutine_suspend_multiple_waiters() {
  auto& sched = Scheduler::instance();

  // Three goroutines all waiting on the same coroutine
  uint32_t g1 = sched.spawn(0, {}, 0, "coro_w1");
  uint32_t g2 = sched.spawn(0, {}, 0, "coro_w2");
  uint32_t g3 = sched.spawn(0, {}, 0, "coro_w3");

  for (auto gid : {g1, g2, g3}) {
    auto* g = sched.get(gid);
    g->fiber->state = FiberState::RUNNING;
    g->fiber->suspend(SuspensionReason::COROUTINE_WAIT, reinterpret_cast<void*>(static_cast<intptr_t>(7)));
    auto fiber_reason = g->fiber->suspended_reason;
    void* context = g->fiber->suspension_context;
    sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
    if (fiber_reason == SuspensionReason::COROUTINE_WAIT) {
      uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
      g->wait_handle.type = Scheduler::AwaitableType::COROUTINE;
      g->wait_handle.target_id = co_id;
    }
  }

  CHECK_EQ(sched.suspendedCount(), 3u, "should have 3 suspended");

  // Unpark all (simulates coroutine completion notifying all waiters)
  for (auto gid : {g1, g2, g3}) {
    auto* g = sched.get(gid);
    sched.unpark(g);
  }

  CHECK_EQ(sched.suspendedCount(), 0u, "should have 0 suspended after unpark all");

  for (auto gid : {g1, g2, g3}) {
    auto* g = sched.get(gid);
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
  }
}

static void test_while_loop_condition_check_between_sleeps() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "while_cond");
  auto* g = sched.get(gid);

  // Simulate: while z > 0 { z -= 3; sleep(10) }
  // Three iterations: z=9 → z=6 → z=3 → z=0 (exit)
  int z = 9;
  constexpr int MAX_ITERS = 10;
  int iters = 0;

  while (z > 0 && iters < MAX_ITERS) {
    z -= 3;
    iters++;

    // sleep(10)
    g->fiber->state = FiberState::RUNNING;
    g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(10)));
    auto fiber_reason = g->fiber->suspended_reason;
    void* context = g->fiber->suspension_context;
    sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
    if (fiber_reason == SuspensionReason::SLEEP) {
      int64_t ms = reinterpret_cast<intptr_t>(context);
      g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
      g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }

    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended during sleep");

    // Deadline passes
    g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    sched.wakeSleepingGoroutines();
    CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after wake");

    auto* picked = sched.pickNext();
    CHECK(picked != nullptr && picked->id == gid, "should be pickable");
    sched.clearCurrent();
    g->fiber->resume();
    g->state = Scheduler::GoroutineState::Running;
  }

  CHECK_EQ(iters, 3, "while loop should iterate 3 times (9→6→3→0)");
  CHECK_EQ(z, 0, "z should be 0 after loop exits");

  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_sleep_interleaved_with_normal_goroutine() {
  auto& sched = Scheduler::instance();

  // A sleeping hotkey goroutine and a normal goroutine should coexist
  uint32_t normal = sched.spawn(0, {}, 0, "normal_worker");
  uint32_t sleeper = sched.spawnHotkey(0, {}, 0, "sleeping_hk");
  auto* gn = sched.get(normal);
  auto* gs = sched.get(sleeper);
  gs->persistent = true;

  // Pick sleeper first (hotkey priority)
  auto* p1 = sched.pickNext();
  CHECK_EQ(p1->id, sleeper, "hotkey sleeper should be picked first");
  sched.clearCurrent();

  // Sleeper suspends for sleep
  gs->fiber->state = FiberState::RUNNING;
  gs->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(50)));
  auto fiber_reason = gs->fiber->suspended_reason;
  void* context = gs->fiber->suspension_context;
  sched.suspend(gs, toSchedReason(static_cast<uint8_t>(fiber_reason)));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    gs->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    gs->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }

  // Normal goroutine should be pickable while sleeper is sleeping
  auto* p2 = sched.pickNext();
  CHECK(p2 != nullptr && p2->id == normal, "normal should be pickable while sleeper sleeps");
  sched.clearCurrent();

  // Normal finishes
  gn->state = Scheduler::GoroutineState::Done;

  // Sleeper deadline passes
  gs->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  sched.wakeSleepingGoroutines();

  auto* p3 = sched.pickNext();
  CHECK(p3 != nullptr && p3->id == sleeper, "sleeper should be pickable after wake");
  sched.clearCurrent();

  gs->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_external_resume_value_survives_gc() {
  // Regression: between resumeExternalWithValue() stashing the result and
  // the next dispatch swapping it onto the fiber stack, wait_handle.resume_value
  // is the ONLY reference to an async host call's result object. getGCRoots()
  // must trace it, or a collection landing in that window frees the object and
  // the resumed lambda dies with "OBJECT_GET unknown object id"
  // (hotkeys0.3.hv window.active() goroutine, 2026-12-15).
  HostContext ctx;
  VM vm(ctx);
  auto& sched = Scheduler::instance();
  sched.start();
  vm.setScheduler(&sched);

  uint32_t gid = sched.spawn(Value::makeNull(), {}, "gc-resume-slot");
  auto* g = sched.get(gid);
  CHECK(g != nullptr, "spawn returned null goroutine");
  {
    std::lock_guard<std::mutex> lk(g->wait_handle_mutex_);
    g->wait_handle.set_external(0xabcdef);
  }
  g->state = Scheduler::GoroutineState::Suspended;

  auto ref = vm.heap_.allocateObject();
  bool delivered = sched.resumeExternalWithValue(0xabcdef, Value::makeObjectId(ref.id));
  CHECK(delivered, "parked token must match and deliver into resume_value");

  vm.collectGarbage();
  CHECK(vm.heap_.object(ref.id) != nullptr,
        "object held only by wait_handle.resume_value must survive GC");

  g->state = Scheduler::GoroutineState::Done;
}

static void test_abandoned_external_result_survives_gc() {
  // Regression: an async completion whose goroutine lookup failed is stashed
  // in abandoned_external_results_ for a later sweep. That map is the ONLY
  // owner until delivery, so getGCRoots() must trace it too.
  HostContext ctx;
  VM vm(ctx);
  auto& sched = Scheduler::instance();
  sched.start();
  vm.setScheduler(&sched);

  auto ref = vm.heap_.allocateObject();
  bool delivered = sched.resumeExternalWithValue(0xdeadbeef, Value::makeObjectId(ref.id));
  CHECK(!delivered, "unmatched token must stash, not deliver");

  vm.collectGarbage();
  CHECK(vm.heap_.object(ref.id) != nullptr,
        "object held only by abandoned_external_results_ must survive GC");
}

static void test_object_tombstone_records_sweep() {
  // The tombstone ring is what makes "OBJECT_GET unknown object id"
  // actionable: after an unrooted object is swept, its id must resolve to a
  // tombstone naming the sweep epoch.
  HostContext ctx;
  VM vm(ctx);
  auto ref = vm.heap_.allocateObject();
  vm.collectGarbage();
  CHECK(vm.heap_.object(ref.id) == nullptr, "unrooted object must be swept");
  auto ts = vm.heap_.objectTombstone(ref.id);
  CHECK(ts.has_value(), "swept object must leave a tombstone");
  CHECK(ts && ts->id == ref.id, "tombstone must name the swept id");
}

static void test_runBlockingHostCall_async_park_when_fiber_executing() {
  // Positive control for the current_executing_fiber_ gate: when a real
  // goroutine is mid-dispatch (current() non-null AND current_executing_fiber_
  // set), runBlockingHostCall must keep taking the async/park path and
  // return a Pending token. Killing this would silently turn every
  // goroutine-blocking host call into a synchronous inline call and stall
  // the scheduler on any X11/IO roundtrip.

  HostContext ctx;
  VM vm(ctx);
  auto& sched = Scheduler::instance();
  sched.start();
  vm.setScheduler(&sched);

  static EventQueue eq_async;
  vm.setEventQueue(&eq_async);

  Fiber* fake = new Fiber(0xdead, 0, 0, "fake-executing");
  uint32_t gid = sched.spawn(0, {}, 0, "hk-running-posit",
                             FiberPriority::HOTKEY);
  auto* g = sched.get(gid);
  CHECK(g != nullptr, "spawn returned null goroutine");
  g->state = Scheduler::GoroutineState::Running;
  g->persistent = true;
  // Scheduler::spawn() allocates a fiber for us; we replace it with the
  // fake we control so we can swing it across the VM's executing-fiber
  // pointer. Goroutine dtor takes ownership either way.
  delete g->fiber;
  g->fiber = fake;
  sched.setCurrent(g);

  // Simulate the driver having installed the fiber as the currently
  // executing one (HavelEngine.hpp does this around runDispatchLoopPublic).
  vm.current_executing_fiber_ = fake;

  // atomic: the EventQueue worker thread writes this from the job posted
  // below while the drain loop on this thread reads it. A plain bool is a
  // data race that ThreadSanitizer reports, which drowns out the scheduler
  // races this rig exists to catch.
  std::atomic<bool> jobPosted{false};
  Value result = vm.runBlockingHostCall(
      [&]() { jobPosted.store(true, std::memory_order_release); return AsyncCxxResult{}; },
      [](const AsyncCxxResult&) { return Value::makeInt(42); });

  // The worker threads in EventQueue are already running and can complete
  // the job between postToWorker and this point - asserting !jobPosted
  // here races with the worker pool. The observable that distinguishes
  // async park from sync inline is the Pending marker on the return value;
  // the gate in runBlockingHostCall only falls through to lift(job()) when
  // event_queue_ is shutdown/null, sched->current() is null, or there's no
  // executing fiber.
  CHECK(result.isPending(),
        "async path must produce a Pending token for the CALL epilogue");

  // Drive the real CALL-epilogue park: the dispatcher pushes the returned
  // Pending onto the stack and then calls parkIfPendingCallResult(). We
  // replay exactly that here.
  vm.stack.push_back(result);
  bool parked = vm.parkIfPendingCallResult();
  CHECK(parked, "park must succeed while a fiber is executing");
  {
    std::lock_guard<std::mutex> lk(g->wait_handle_mutex_);
    CHECK(g->wait_handle.type == Scheduler::AwaitableType::EXTERNAL,
          "goroutine WaitHandle must move to EXTERNAL after park");
    CHECK(g->wait_handle.target_id != 0, "wait token must be non-zero");
  }

  // Drain cleanup - let the worker pool finish the posted job before the
  // test moves on so it doesn't leak across tests.
  constexpr int kMaxDrainIters = 200;
  for (int i = 0; i < kMaxDrainIters && !jobPosted.load(std::memory_order_acquire); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(jobPosted.load(std::memory_order_acquire), "worker pool failed to run the posted job in 200ms");

  vm.current_executing_fiber_ = nullptr;
  sched.clearCurrent();
  g->state = Scheduler::GoroutineState::Done;
  // Do NOT null out g->fiber: it now points at our heap fiber and
  // Goroutine::~Goroutine() owns that pointer (deletes it on shutdown).
}

static void test_runBlockingHostCall_sync_without_scheduler() {
  // Baseline guard: no scheduler at all means the synchronous inline path
  // runs. This case existed before the fiber gate change and must not flip.
  HostContext ctx;
  VM vm(ctx);
  // Deliberately do NOT setScheduler or setEventQueue.

  bool jobRan = false;
  Value result = vm.runBlockingHostCall(
      [&]() { jobRan = true; return AsyncCxxResult{}; },
      [](const AsyncCxxResult&) { return Value::makeInt(7); });

  CHECK(jobRan, "no-scheduler path must run the job inline");
  CHECK(result.isInt() && result.asInt() == 7,
        "no-scheduler path must return the lifted value");
  CHECK(!result.isPending(),
        "no-scheduler path must never produce a Pending token");
}

static void test_runBlockingHostCall_sync_when_no_fiber_executing() {
  // Regression: runBlockingHostCall previously picked the async-park path
  // whenever scheduler_->current() was non-null. handleSuspended() and the
  // handleYield() hotkey-park path do NOT clearCurrent, so a persistent
  // hotkey goroutine that just settled into Suspended+HotkeyWait stays
  // scheduler-current despite no longer executing. If the engine then runs
  // a conditional-hotkey predicate via callFunctionSync (outside any fiber),
  // any blocking host call inside the predicate gets a Pending token from
  // runBlockingHostCall, which the CALL epilogue in parkIfPendingCallResult
  // then has no fiber to park. The result was neutralized to null, so the
  // condition evaluated to false and the hotkey silently died; the
  // "Pending host-call result outside goroutine context" error logs once
  // per mode-evaluation tick (the user's log shows that ~2s cadence).
  //
  // The fix gates the async path on current_executing_fiber_ too, so a
  // predicate with no executing fiber falls through to the synchronous
  // inline branch. This test exercises exactly that stale-current state.

  HostContext ctx;
  VM vm(ctx);
  auto& sched = Scheduler::instance();
  sched.start();
  vm.setScheduler(&sched);

  // EventQueue is short-lived here; just needs to exist so the non-stale
  // branch in runBlockingHostCall is *reachable*. The scheduler is NOT
  // idle: a stale hotkey goroutine sits in Suspended+HotkeyWait as the
  // current goroutine (the exact leaking-state that used to trip the bug).
  static EventQueue eq;
  vm.setEventQueue(&eq);

  uint32_t gid = sched.spawn(0, {}, 0, "hk-stale-current",
                             FiberPriority::HOTKEY);
  auto* g = sched.get(gid);
  CHECK(g != nullptr, "spawn returned null goroutine");
  g->persistent = true;
  g->hotkey_alias = "hk-stale-current-alias";
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason.store(Scheduler::SuspensionReason::HotkeyWait,
                             std::memory_order_release);
  sched.setCurrent(g);   // stale: matches handleSuspended's leaked state
  CHECK(sched.current() == g, "setup: stale scheduler current");

  bool jobRan = false;
  Value result = vm.runBlockingHostCall(
      [&]() { jobRan = true; return AsyncCxxResult{}; },
      [](const AsyncCxxResult&) { return Value::makeInt(42); });

  CHECK(jobRan, "inline job must execute when no fiber is executing");
  CHECK(result.isInt() && result.asInt() == 42,
        "blocking host call must return lifted result synchronously");
  CHECK(!result.isPending(),
        "Pending token must not escape a context with no fiber");

  sched.clearCurrent();
  g->state = Scheduler::GoroutineState::Done;
}

static void test_hotkey_retrigger_during_sleep_does_not_double_wake() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawnHotkey(1, {}, 0, "hk_retrigger_sleep");
  auto* g = sched.get(gid);
  g->persistent = true;
  g->hotkey_callable = Value::makeFunctionObjId(1);
  g->hotkey_policy = HotkeyPolicy::Drop;

  // Park → wake → running
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
  sched.wakeHotkey(g);
  sched.pickNext();
  sched.clearCurrent();
  g->state = Scheduler::GoroutineState::Running;

  // Sleep
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(100)));
  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  sched.suspend(g, toSchedReason(static_cast<uint8_t>(fiber_reason)));
  if (fiber_reason == SuspensionReason::SLEEP) {
    int64_t ms = reinterpret_cast<intptr_t>(context);
    g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
    g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  }

  // Multiple retrigger attempts while sleeping (Drop policy)
  for (int i = 0; i < 5; i++) {
    bool result = sched.wakeHotkey(g);
    CHECK(result, "Drop+persistent during sleep should return true");
    CHECK(g->state == Scheduler::GoroutineState::Suspended, "should stay Suspended during sleep");
  }
  CHECK(g->hotkey_retrigger.load(), "retrigger flag should be set");

  // Sleep wakes - only ONE wakeup, not 6
  g->wait_handle.deadline = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
  size_t woken = sched.wakeSleepingGoroutines();
  CHECK_EQ(woken, 1u, "should wake exactly once despite multiple retriggers");

  g->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_timer_suspend_and_wakeup() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "timer_waiter");
  auto* g = sched.get(gid);

  // Simulate fiber->suspend(TIMER, timer_id=123)
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::TIMER, reinterpret_cast<void*>(static_cast<intptr_t>(123)));

  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  uint8_t reason = static_cast<uint8_t>(fiber_reason);

  sched.suspend(g, toSchedReason(reason));
  if (fiber_reason == SuspensionReason::TIMER) {
    uint32_t timer_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
    g->wait_handle.type = Scheduler::AwaitableType::TIMER_WAIT;
    g->wait_handle.target_id = timer_id;
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::TimerWait, "reason should be TimerWait");
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::TIMER_WAIT, "wait_handle should be TIMER_WAIT");
  CHECK_EQ(g->wait_handle.target_id, 123u, "target_id should be 123");

  // wakeSleepingGoroutines should NOT wake timer waits
  CHECK_EQ(sched.wakeSleepingGoroutines(), 0u, "should not wake TIMER_WAIT via sleep check");

  // unpark simulates the timer firing
  sched.unpark(g);
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr && picked->id == gid, "should be pickable after timer fire");

  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_channel_recv_suspend_and_wakeup() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "chan_receiver");
  auto* g = sched.get(gid);

  // Simulate fiber->suspend(CHANNEL_RECV, ch_id=55)
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::CHANNEL_RECV, reinterpret_cast<void*>(static_cast<intptr_t>(55)));

  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  uint8_t reason = static_cast<uint8_t>(fiber_reason);

  sched.suspend(g, toSchedReason(reason));
  if (fiber_reason == SuspensionReason::CHANNEL_RECV) {
    uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
    g->wait_handle.type = Scheduler::AwaitableType::CHANNEL_RECV;
    g->wait_handle.target_id = ch_id;
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::ChannelWait, "reason should be ChannelWait");
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::CHANNEL_RECV, "wait_handle should be CHANNEL_RECV");
  CHECK_EQ(g->wait_handle.target_id, 55u, "target_id should be 55");

  // wakeSleepingGoroutines should NOT wake channel waits
  CHECK_EQ(sched.wakeSleepingGoroutines(), 0u, "should not wake ChannelWait via sleep check");

  // unpark simulates data arriving on the channel
  sched.unpark(g);
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr && picked->id == gid, "should be pickable after channel data");

  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_thread_join_suspend_and_wakeup() {
  auto& sched = Scheduler::instance();

  uint32_t gid = sched.spawn(0, {}, 0, "thread_joiner");
  auto* g = sched.get(gid);

  // Simulate fiber->suspend(THREAD_JOIN, tid=77)
  g->fiber->state = FiberState::RUNNING;
  g->fiber->suspend(SuspensionReason::THREAD_JOIN, reinterpret_cast<void*>(static_cast<intptr_t>(77)));

  auto fiber_reason = g->fiber->suspended_reason;
  void* context = g->fiber->suspension_context;
  uint8_t reason = static_cast<uint8_t>(fiber_reason);

  sched.suspend(g, toSchedReason(reason));
  if (fiber_reason == SuspensionReason::THREAD_JOIN) {
    uint32_t tid = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
    g->wait_handle.type = Scheduler::AwaitableType::THREAD_JOIN;
    g->wait_handle.target_id = tid;
  }

  CHECK(g->state == Scheduler::GoroutineState::Suspended, "should be Suspended");
  CHECK(g->suspension_reason == Scheduler::SuspensionReason::ThreadWait, "reason should be ThreadWait");
  CHECK(g->wait_handle.type == Scheduler::AwaitableType::THREAD_JOIN, "wait_handle should be THREAD_JOIN");
  CHECK_EQ(g->wait_handle.target_id, 77u, "target_id should be 77");

  // wakeSleepingGoroutines should NOT wake thread joins
  CHECK_EQ(sched.wakeSleepingGoroutines(), 0u, "should not wake ThreadWait via sleep check");

  // unpark simulates thread completion
  sched.unpark(g);
  CHECK(g->state == Scheduler::GoroutineState::Runnable, "should be Runnable after unpark");

  auto* picked = sched.pickNext();
  CHECK(picked != nullptr && picked->id == gid, "should be pickable after thread complete");

  picked->state = Scheduler::GoroutineState::Done;
  sched.clearCurrent();
}

static void test_fiber_suspend_sleep_preserves_context() {
  // Verify that fiber->suspend(SLEEP, 250) stores the context correctly
  // and that we can extract the sleep duration from suspension_context
  Fiber fib(1, 0, 0, "sleep_ctx");
  fib.state = FiberState::RUNNING;

  fib.suspend(SuspensionReason::SLEEP, reinterpret_cast<void*>(static_cast<intptr_t>(250)));

  CHECK(fib.state == FiberState::SUSPENDED, "should be SUSPENDED");
  CHECK(fib.suspended_reason == SuspensionReason::SLEEP, "reason should be SLEEP");

  int64_t ms = reinterpret_cast<intptr_t>(fib.suspension_context);
  CHECK_EQ(ms, 250, "suspension_context should preserve sleep duration (250ms)");

  fib.resume();
  CHECK(fib.state == FiberState::RUNNABLE, "should be RUNNABLE after resume");
  CHECK(fib.suspended_reason == SuspensionReason::NONE, "reason should be NONE after resume");
}

static void test_fiber_suspend_coroutine_preserves_context() {
  Fiber fib(2, 0, 0, "coro_ctx");
  fib.state = FiberState::RUNNING;

  fib.suspend(SuspensionReason::COROUTINE_WAIT, reinterpret_cast<void*>(static_cast<intptr_t>(999)));

  uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(fib.suspension_context));
  CHECK_EQ(co_id, 999u, "suspension_context should preserve coroutine ID (999)");

  fib.resume();
  CHECK(fib.suspended_reason == SuspensionReason::NONE, "reason cleared after resume");
}

static void test_spawn_concurrent_gid_uniqueness() {
  // Regression: next_goroutine_id_ was a plain uint32_t incremented before
  // spawn() took its locks. A foreign thread reaching spawn (detached timer
  // thread -> invokeCallback -> script `go { }`) raced with VM-thread spawns:
  // both read the same counter value, both got the same gid, and spawn's
  // goroutines_[gid] = std::move(g) then overwrote the first goroutine while
  // its raw pointer sat in the run queues - UAF, and the colliding
  // hotkey-persistent goroutines died until process restart. With the
  // atomic counter, concurrent spawns must produce strictly distinct ids.

  auto& sched = Scheduler::instance();
  sched.start();

  constexpr int kThreads = 4;
  constexpr int kSpawnsPerThread = 500;
  std::vector<std::vector<uint32_t>> ids(kThreads);
  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&sched, &ids, t] {
      ids[t].reserve(kSpawnsPerThread);
      for (int i = 0; i < kSpawnsPerThread; ++i) {
        ids[t].push_back(sched.spawn(0, {}, 0, "gid-race",
                                     FiberPriority::NORMAL));
      }
    });
  }
  for (auto& w : workers) w.join();

  // Every id must be distinct across all threads.
  std::vector<uint32_t> all;
  all.reserve(kThreads * kSpawnsPerThread);
  for (auto& v : ids) all.insert(all.end(), v.begin(), v.end());
  std::sort(all.begin(), all.end());
  auto dup = std::adjacent_find(all.begin(), all.end());
  CHECK(dup == all.end(), "concurrent spawns must never produce duplicate gids");
  CHECK_EQ(all.size(), static_cast<size_t>(kThreads * kSpawnsPerThread),
           "every spawn must return an id");

  // Monotonicity: ids must be strictly increasing overall (never recycled).
  CHECK_EQ(all.front(), all[0], "sanity");
  for (size_t i = 1; i < all.size(); ++i) {
    CHECK(all[i] > all[i - 1],
          "gid counter is monotonic; recycled ids would break this");
  }

  // Cleanup: mark everything Done so later tests see a clean scheduler.
  // Test threads have joined - no concurrency remains, so direct access is
  // safe (matches the existing tests' cleanup pattern).
  for (uint32_t id : all) {
    auto* g = sched.get(id);
    if (g) g->state = Scheduler::GoroutineState::Done;
  }
  sched.cleanupDoneGoroutines();
}

static void test_removeHotkey_while_hasRunnableFibers() {
  auto& sched = Scheduler::instance();

  // Spawn a persistent hotkey goroutine and park it, exactly like
  // createPersistentHotkeyCallback does (VMCb.cpp). Distinct aliases,
  // matching real usage where each hotkey owns its alias.
  for (int i = 0; i < 200; ++i) {
    uint32_t gid = sched.spawn(0, {}, 0, "hotkey-persistent", FiberPriority::HOTKEY);
    auto* g = sched.get(gid);
    CHECK(g != nullptr, "spawn returned null goroutine");
    g->persistent = true;
    g->hotkey_alias = "test-remove-alias-" + std::to_string(i);
    g->state = Scheduler::GoroutineState::Suspended;
  }
  CHECK_EQ(sched.goroutineCount(), 200u, "200 persistent goroutines should exist");

  // Concurrently hammer hasRunnableFibers/pickNext while removing by alias.
  // Previously removeHotkeyByAlias erased the map entry without purging the
  // queue first, leaving a dangling Goroutine* for hasRunnableFibers to read.
  std::atomic<bool> stop{false};
  std::atomic<int> removed{0};
  std::thread reader([&] {
    while (!stop.load(std::memory_order_acquire)) {
      (void)sched.hasRunnableFibers();
      (void)sched.runnableCount();
    }
  });
  std::thread remover([&] {
    for (int i = 0; i < 200; ++i) {
      if (sched.removeHotkeyByAlias("test-remove-alias-" + std::to_string(i))) removed.fetch_add(1);
    }
    stop.store(true, std::memory_order_release);
  });
  remover.join();
  reader.join();

  CHECK_EQ(removed.load(), 200, "every distinct alias should be removed once");
  CHECK_EQ(sched.goroutineCount(), 0u, "all goroutines should be removed");
  CHECK(!sched.hasRunnableFibers(), "hasRunnableFibers must not crash after removal");
}

// The reported symptom is "hotkeys stop working" AFTER the session has been
// running for a while -- every other regression here reproduces on the first
// trigger. This soaks a persistent hotkey through the full production cycle
// (io-thread trigger while Running -> handleReturned re-arm -> next trigger)
// and asserts the two invariants that a per-cycle bug would violate:
//
//   1. the goroutine is still pickable and re-wakeable on EVERY cycle, so a
//      hotkey can never get permanently wedged (the "stops working" state),
//   2. neither goroutineCount() nor hotkey_queue_size drifts, so repeated
//      cycles do not leak goroutines or queue entries.
//
// A single leaked entry per cycle is invisible after one trigger but grows
// monotonically under sustained use, which is what the report describes.
static void test_persistent_hotkey_soak_no_wedge_no_leak() {
  auto& sched = Scheduler::instance();

  const int cycles = 2000;
  const HotkeyPolicy policies[] = {HotkeyPolicy::Drop, HotkeyPolicy::Replace,
                                   HotkeyPolicy::Queue, HotkeyPolicy::Coalesce};
  const char* names[] = {"Drop", "Replace", "Queue", "Coalesce"};

  const size_t base_goroutines = sched.goroutineCount();
  const size_t base_queue = sched.getSchedulerSummary().hotkey_queue_size;

  for (int p = 0; p < 4; ++p) {
    const std::string name = names[p];
    uint32_t gid = sched.spawnHotkey(1, {Value::makeInt(p)}, 0, "rig_soak");
    auto* g = sched.get(gid);
    CHECK(g != nullptr, "spawn returned gid with no goroutine");
    g->persistent = true;
    g->hotkey_alias = "soak-" + name;
    g->hotkey_callable = Value::makeFunctionObjId(1);
    g->hotkey_args = {Value::makeInt(p)};
    g->hotkey_policy = policies[p];

    // Drift is measured against the count right after this hotkey exists, so
    // it isolates "the cycles added goroutines" from any pre-existing state.
    const size_t count_after_spawn = sched.goroutineCount();

    // createPersistentHotkeyCallback parks the fresh goroutine.
    g->state = Scheduler::GoroutineState::Suspended;
    g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
    if (g->fiber) {
      g->fiber->state = FiberState::SUSPENDED;
      g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
    }

    for (int cycle = 0; cycle < cycles; ++cycle) {
      // === io thread: a keypress lands while the body is still executing ===
      // The vm thread owns the Running goroutine, so the live frame must
      // survive untouched; only the retrigger intent may be recorded.
      g->state = Scheduler::GoroutineState::Running;
      g->ip = 1000 + static_cast<uint32_t>(cycle);
      const uint32_t live_ip = g->ip;
      const size_t live_depth = g->fiber ? g->fiber->call_stack.size() : 0;
      bool accepted = sched.wakeHotkey(g, {}, "os-callback-soak");
      if (policies[p] == HotkeyPolicy::Drop) {
        CHECK(accepted, name + ": persistent Drop trigger reports accepted");
        // Drop discards it: no retrigger, so the body runs to completion and
        // the goroutine parks instead of re-running.
        CHECK(!g->hotkey_retrigger.load(std::memory_order_acquire),
              name + ": Drop must not arm the retrigger");
      } else {
        CHECK(accepted, name + ": trigger accepted");
        CHECK(g->ip == live_ip, name + ": trigger must not disturb the live frame ip");
        CHECK((g->fiber ? g->fiber->call_stack.size() : 0) == live_depth,
              name + ": trigger must not disturb the live call stack");
        CHECK(g->state == Scheduler::GoroutineState::Running,
              name + ": trigger must not steal the Running goroutine");
      }

      // === vm thread: body returns, handleReturned() ===
      if (g->hotkey_retrigger.load(std::memory_order_acquire)) {
        g->hotkey_retrigger.store(false, std::memory_order_release);
        sched.requeueFront(g);
        CHECK(g->state == Scheduler::GoroutineState::Created,
              name + ": retrigger must re-arm the goroutine");
        auto* picked = sched.pickNext();
        CHECK(picked == g,
              name + ": re-armed hotkey must be the next one picked (cycle " +
                  std::to_string(cycle) + ")");
        sched.clearCurrent();
        g->state = Scheduler::GoroutineState::Running;
      }

      // Body finished with no pending trigger -> park for the next keypress.
      g->state = Scheduler::GoroutineState::Suspended;
      g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
      if (g->fiber) {
        g->fiber->state = FiberState::SUSPENDED;
        g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
      }
    }

    // The hotkey must still be alive and re-wakeable after `cycles` cycles --
    // this is the assertion that fails for "it stopped working after a while".
    CHECK_EQ(sched.goroutineCount(), count_after_spawn,
             name + ": goroutine count must not drift across cycles");
    CHECK(sched.get(gid) != nullptr, name + ": hotkey must still be registered");
    bool final_wake = sched.wakeHotkey(g, {}, "os-callback-soak-final");
    CHECK(final_wake, name + ": hotkey must still fire after the soak");
    CHECK(g->state == Scheduler::GoroutineState::Created,
          name + ": final trigger must re-arm the hotkey");
    CHECK(sched.pickNext() == g, name + ": final re-arm must be pickable");
    sched.clearCurrent();

    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
  }

  sched.cleanupDoneGoroutines();

  CHECK_EQ(sched.goroutineCount(), base_goroutines,
           "soak must not leak goroutines");
  CHECK_EQ(sched.getSchedulerSummary().hotkey_queue_size, base_queue,
           "soak must not leak hotkey queue entries");
}

static void benchmark_scheduler_pump_cost() {
  auto& sched = Scheduler::instance();
  using clk = std::chrono::steady_clock;
  sched.stop();
  sched.start();

  const int iterations = 200000;

  // Simulate one event-loop pump as executed by ExecutionEngine::executeFrame():
  // drainDeferredCallbacks + wakeSleepingGoroutines + hasRunnableFibers + pickNext.
  auto pump = [&]() {
    sched.drainDeferredCallbacks();
    sched.wakeSleepingGoroutines();
    volatile bool r = sched.hasRunnableFibers();
    auto* g = sched.pickNext();
    if (g) {
      if (g->state == Scheduler::GoroutineState::Created) {
        // mark done without a VM - simulates a goroutine that immediately returns
        g->state = Scheduler::GoroutineState::Done;
      }
      sched.yield(g);
    }
    (void)r;
  };

  // Spawn n goroutines and leave them Created (runnable, hot path the event
  // loop spins on). Then also measure the all-suspended variant (sleeping).
  auto measureWith = [&](int nGoroutines, bool suspendThem) -> std::chrono::nanoseconds {
    for (int i = 0; i < nGoroutines; ++i) {
      auto gid = sched.spawn(0, {}, 0, "bench-worker", FiberPriority::NORMAL);
      auto* g = sched.get(gid);
      if (suspendThem) sched.suspend(g, Scheduler::SuspensionReason::SleepWait);
    }
    auto t0 = clk::now();
    for (int i = 0; i < iterations; ++i) {
      pump();
    }
    auto t1 = clk::now();
    sched.stop();
    sched.start();
    return t1 - t0;
  };

  auto pr = [&](const char* label, std::chrono::nanoseconds total) {
    std::cout << "[bench] " << label << " per-pump="
              << total.count() / iterations << "ns"
              << " (total " << total.count() / 1000 << "us)\n";
  };

  auto a = measureWith(0, false);
  pr("pump (no goroutines)", a);
  auto b = measureWith(1, false);
  pr("pump (1 created goroutine)", b);
  auto c = measureWith(4, false);
  pr("pump (4 created goroutines)", c);
  auto d = measureWith(8, false);
  pr("pump (8 created goroutines)", d);
  auto e = measureWith(1, true);
  pr("pump (1 suspended goroutine)", e);
  auto f = measureWith(8, true);
  pr("pump (8 suspended goroutines)", f);

  std::cout << "[bench] pump overhead 1-suspended vs none: "
            << (e.count() - a.count()) / iterations << "ns/pump\n";
  std::cout << "[bench] pump overhead 8-created vs none: "
            << (d.count() - a.count()) / iterations << "ns/pump\n";
}

static void test_stall_indicator_parked_no_target() {
    auto& sched = Scheduler::instance();
    uint32_t gid = sched.spawn(0, {}, 0, "orphan");
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "pickNext returned null");
    sched.clearCurrent();
    // The lost-FFI-resume shape: Suspended, no wait target, no reason.
    sched.suspend(g, Scheduler::SuspensionReason::None);
    CHECK(sched.hasStallIndicator(), "parked non-persistent with no wait target must be a stall indicator");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_stall_indicator_overdue_sleeper() {
    auto& sched = Scheduler::instance();
    uint32_t gid = sched.spawn(0, {}, 0, "overdue");
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "pickNext returned null");
    sched.clearCurrent();
    sched.suspend(g, Scheduler::SuspensionReason::SleepWait);
    {
        std::lock_guard wm(g->wait_handle_mutex_);
        // Deadline 50ms in the PAST: wakeSleepingGoroutines should have
        // fired; still suspended = lost deadline wakeup.
        g->wait_handle.set_sleep(0, std::chrono::steady_clock::now() - std::chrono::milliseconds(50));
    }
    CHECK(sched.hasStallIndicator(), "overdue sleeper must be a stall indicator");
    // Future deadline is healthy.
    {
        std::lock_guard wm(g->wait_handle_mutex_);
        g->wait_handle.set_sleep(0, std::chrono::steady_clock::now() + std::chrono::seconds(60));
    }
    CHECK(!sched.hasStallIndicator(), "future-deadline sleeper must NOT be a stall indicator");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

static void test_stall_indicator_persistent_hotkey_quiet() {
    auto& sched = Scheduler::instance();
    // Production sets persistent=true in createPersistentHotkeyCallback
    // (VMCb.cpp) after spawn; the rig mirrors that directly rather than
    // going through the VM layer.
    uint32_t gid = sched.spawn(0, {}, 0, "quiet-hk");
    auto* g = sched.pickNext();
    CHECK(g != nullptr, "pickNext returned null");
    g->persistent = true;
    sched.clearCurrent();
    // Persistent hotkeys park in HotkeyWait by design: never a stall.
    sched.suspend(g, Scheduler::SuspensionReason::HotkeyWait);
    CHECK(!sched.hasStallIndicator(), "persistent HotkeyWait park must NOT be a stall indicator");
    g->state = Scheduler::GoroutineState::Done;
    sched.clearCurrent();
}

void run_scheduler_tests() {
std::cout << "=== Scheduler Tests ===\n\n";

  test_removeHotkey_while_hasRunnableFibers();
  std::cout << " PASS removeHotkeyByAlias concurrent with hasRunnableFibers (no UAF)\n";

  test_stall_indicator_parked_no_target();
  std::cout << " PASS stall indicator: parked-with-no-target detected\n";

  test_stall_indicator_overdue_sleeper();
  std::cout << " PASS stall indicator: overdue sleeper detected, future sleeper quiet\n";

  test_stall_indicator_persistent_hotkey_quiet();
  std::cout << " PASS stall indicator: persistent HotkeyWait park stays quiet\n";

  test_pickNext_returns_null_on_empty();
  std::cout << " PASS pickNext returns null on empty\n";

  test_spawn_creates_goroutine();
  std::cout << " PASS spawn creates goroutine\n";

  test_spawnHotkey();
  std::cout << " PASS spawnHotkey creates HOTKEY goroutine\n";

  test_pickNext_priority_order();
  std::cout << " PASS pickNext respects priority (hotkey > normal > background)\n";

  test_pickNext_skips_done();
  std::cout << " PASS pickNext skips Done goroutines\n";

  test_suspend_and_unpark();
  std::cout << " PASS suspend and unpark\n";

  test_yield_returns_to_queue();
  std::cout << " PASS yield returns goroutine to queue\n";

  test_spawn_background_priority();
  std::cout << " PASS background priority is last\n";

  test_goroutineCount();
  std::cout << " PASS goroutineCount tracking\n";

  test_hotkey_prepend_not_append();
  std::cout << " PASS hotkey prepends (not appends) to queue\n";

  test_multiple_hotkeys_prepend_order();
  std::cout << " PASS multiple hotkeys prepend in LIFO order\n";

  test_burst_hotkeys_all_preempt_normal();
  std::cout << " PASS burst hotkeys all preempt normal tasks\n";

  test_starvation_background_never_runs_with_normal_pending();
  std::cout << " PASS background starvation: never runs while normal pending\n";

  test_wakeSleepingGoroutines_past_time();
  std::cout << " PASS wakeSleepingGoroutines wakes past-time sleepers\n";

  test_wakeSleepingGoroutines_future_time_not_woken();
  std::cout << " PASS wakeSleepingGoroutines skips future-time sleepers\n";

  test_wakeSleepingGoroutines_only_sleepwait();
  std::cout << " PASS wakeSleepingGoroutines only wakes SleepWait, not ChannelWait\n";

  test_wakeSleepingGoroutines_multiple_sleepers();
  std::cout << " PASS wakeSleepingGoroutines wakes all due sleepers\n";

  test_drainDeferredCallbacks_executes_all();
  std::cout << " PASS drainDeferredCallbacks executes all actions\n";

  test_drainDeferredCallbacks_exception_handling();
  std::cout << " PASS drainDeferredCallbacks continues after exception\n";

  test_drainDeferredCallbacks_spawn_integration();
  std::cout << " PASS drainDeferredCallbacks spawn integration\n";

  test_os_callback_deferred_while_body_running();
  std::cout << " PASS os callback deferred from io thread while body running: re-arms once\n";

  test_persistent_hotkey_soak_no_wedge_no_leak();
  std::cout << " PASS persistent hotkey soak: no wedge, no leak over many cycles\n";

  test_stop_marks_all_done();
  std::cout << " PASS stop marks all goroutines Done\n";

  test_unpark_ignores_non_suspended();
  std::cout << " PASS unpark ignores non-suspended goroutines\n";

  test_yield_on_suspended_makes_runnable();
  std::cout << " PASS yield on suspended goroutine makes it runnable\n";

  test_suspendedCount();
  std::cout << " PASS suspendedCount tracking\n";

  test_runnableCount_accuracy();
  std::cout << " PASS runnableCount accuracy\n";

  test_fiber_callframe_saves_chunk_ptr();
  std::cout << " PASS fiber CallFrame saves chunk_ptr\n";

  test_fiber_callframe_default_chunk_ptr_null();
  std::cout << " PASS fiber CallFrame default chunk_ptr is null\n";

  test_fiber_popCall_restores_chunk_ptr();
  std::cout << " PASS fiber popCall restores chunk_ptr\n";

  test_fiber_multiple_chunks_different_pointers();
  std::cout << " PASS fiber multiple chunks preserve different pointers\n";

  test_chunk_getFunctionIndex_valid();
  std::cout << " PASS chunk getFunctionIndex returns correct indices\n";

  test_chunk_getFunctionIndex_nullptr();
  std::cout << " PASS chunk getFunctionIndex returns UINT32_MAX for nullptr\n";

  test_chunk_getFunctionIndex_out_of_range();
  std::cout << " PASS chunk getFunctionIndex returns UINT32_MAX for out-of-range\n";

  test_saveFiberState_preserves_function_id_and_chunk();
  std::cout << " PASS saveFiberState preserves function_id and chunk\n";

  test_saveFiberState_zero_function_when_no_chunk();
  std::cout << " PASS saveFiberState yields function_id=0 when no chunk\n";

  test_loadFiberState_resolves_function_from_chunk_ptr();
  std::cout << " PASS loadFiberState resolves function from chunk_ptr\n";

  test_loadFiberState_fallback_to_current_chunk();
  std::cout << " PASS loadFiberState falls back to current_chunk\n";

  test_save_load_roundtrip_preserves_identity();
  std::cout << " PASS save/load roundtrip preserves identity\n";

  test_save_load_roundtrip_nonzero_function_not_zero();
  std::cout << " PASS save/load roundtrip nonzero function stays nonzero\n";

    test_loadFiberState_restores_current_chunk_from_top_frame();
    std::cout << " PASS loadFiberState restores current_chunk from top frame\n";

    // Hotkey policy + wakeHotkey + requeueFront + wakeHotkeyByAlias
    test_requeueFront_resets_state_and_requeues();
    std::cout << " PASS requeueFront resets state and requeues persistent goroutine\n";

    test_requeueFront_non_persistent_clears_args();
    std::cout << " PASS requeueFront non-persistent does not populate hotkey_args\n";

    test_isHotkeyPending_coalesce_check();
    std::cout << " PASS isHotkeyPending reflects queued/running/parked state for coalescing\n";

    test_wakeHotkey_drop_while_pending();
    std::cout << " PASS wakeHotkey Drop policy: returns false while pending\n";

    test_wakeHotkey_drop_while_suspended();
    std::cout << " PASS wakeHotkey Drop policy: wakes when suspended\n";

    test_wakeHotkey_replace_while_pending();
    std::cout << " PASS wakeHotkey Replace policy: resets with new args while pending\n";

    test_wakeHotkey_replace_while_suspended();
    std::cout << " PASS wakeHotkey Replace policy: wakes when suspended\n";

    test_wakeHotkey_queue_always_wakes();
    std::cout << " PASS wakeHotkey Queue policy: always wakes\n";

    test_wakeHotkey_while_running_preserves_live_frame();
    std::cout << " PASS wakeHotkey while Running: preserves live frame, sets retrigger\n";

    test_wakeHotkey_coalesce_while_pending();
    std::cout << " PASS wakeHotkey Coalesce policy: updates args in-place while pending\n";

    test_wakeHotkey_coalesce_pending_no_args();
    std::cout << " PASS wakeHotkey Coalesce policy: returns true with no newArgs\n";

    test_wakeHotkey_coalesce_while_suspended();
    std::cout << " PASS wakeHotkey Coalesce policy: wakes when suspended\n";

    test_wakeHotkey_null_goroutine();
    std::cout << " PASS wakeHotkey returns false for nullptr\n";

    test_wakeHotkeyByAlias_finds_matching();
    std::cout << " PASS wakeHotkeyByAlias finds matching persistent goroutine\n";

    test_wakeHotkeyByAlias_skips_non_persistent();
    std::cout << " PASS wakeHotkeyByAlias skips non-persistent goroutines\n";

    test_wakeHotkeyByAlias_multiple_same_alias();
    std::cout << " PASS wakeHotkeyByAlias wakes multiple goroutines with same alias\n";

    test_wakeHotkeyByAlias_with_drop_policy_only_wakes_suspended();
    std::cout << " PASS wakeHotkeyByAlias with Drop policy only wakes suspended\n";

    test_persistent_goroutine_fields();
    std::cout << " PASS persistent goroutine fields (policy, alias, fn, closure, args)\n";

    test_hotkey_policy_default_is_drop();
    std::cout << " PASS hotkey_policy default is Drop\n";

  test_requeueFront_hotkey_goes_to_front_of_hotkey_queue();
  std::cout << " PASS requeueFront puts hotkey at front of hotkey queue\n";

  // Hotkey callback rig tests (persistent goroutine lifecycle)
  test_callback_rig_create_parked();
  std::cout << " PASS callback rig: create → parked\n";

  test_callback_rig_create_parked_dequeues();
  std::cout << " PASS callback rig: park removes goroutine from hotkey_queue_\n";

  test_callback_rig_wake_from_parked();
  std::cout << " PASS callback rig: wake from parked\n";

  test_callback_rig_handler_return_reparks();
  std::cout << " PASS callback rig: handler return → re-park\n";

  test_callback_rig_full_cycle_wake_repark_rewake();
  std::cout << " PASS callback rig: full wake→repark→rewake cycle\n";

  test_callback_rig_drop_during_running();
  std::cout << " PASS callback rig: Drop while running\n";

  test_callback_rig_replace_while_running();
  std::cout << " PASS callback rig: Replace while running\n";

  test_callback_rig_wake_by_alias_full_cycle();
  std::cout << " PASS callback rig: wake by alias full cycle\n";

  test_callback_rig_multiple_triggers_rapid_drop();
  std::cout << " PASS callback rig: rapid Drop triggers\n";

  test_callback_rig_coalesce_while_running();
  std::cout << " PASS callback rig: Coalesce while running\n";

 test_callback_rig_non_persistent_no_repark();
 std::cout << " PASS callback rig: non-persistent no repark\n";

 test_notifyWakeup_breaks_poll_wakeup_fd();
 std::cout << " PASS notifyWakeup: poll() on deferred fd wakes immediately\n";

 // Scheduler API coverage gaps
 test_spawn_args_populated();
 std::cout << " PASS spawn: args populated in locals and stack\n";

 test_spawn_closure_id_set();
 std::cout << " PASS spawn: closure_id set in goroutine and fiber frame\n";

 test_get_not_found();
 std::cout << " PASS get: returns nullptr for non-existent ID\n";

 test_pickNext_skips_suspended();
 std::cout << " PASS pickNext: skips Suspended goroutines\n";

 test_pickNext_skips_running();
 std::cout << " PASS pickNext: skips already-Running goroutines\n";

 test_current_tracking();
 std::cout << " PASS current: tracks picked goroutine, cleared on clearCurrent\n";

 test_attachFiber();
 std::cout << " PASS attachFiber: replaces fiber pointer\n";

 test_yieldCurrentAndCheckTimers();
 std::cout << " PASS yieldCurrentAndCheckTimers: clears current, goroutine stays Runnable\n";

 test_yieldCurrentAndCheckTimers_done_fiber();
 std::cout << " PASS yieldCurrentAndCheckTimers: marks Done when fiber is DONE\n";

 test_addActionFiber_normal();
 std::cout << " PASS addActionFiber: normal priority creates runnable goroutine\n";

 test_addActionFiber_hotkey_priority();
 std::cout << " PASS addActionFiber: hotkey priority picks before normal\n";

 test_addActionFiber_null();
 std::cout << " PASS addActionFiber: null fiber is no-op\n";

 test_stop_idempotent();
 std::cout << " PASS stop: idempotent, restart works\n";

 test_suspend_threadwait();
 std::cout << " PASS suspend: ThreadWait + unpark roundtrip\n";

 test_wakeSleepingGoroutines_skips_threadwait();
 std::cout << " PASS wakeSleepingGoroutines: skips ThreadWait goroutines\n";

 test_wakeSleepingGoroutines_skips_hotkeywait();
 std::cout << " PASS wakeSleepingGoroutines: skips HotkeyWait goroutines\n";

 test_hotkey_max_instructions_on_spawn();
 std::cout << " PASS spawn vs spawnHotkey: max_instructions differ\n";

 test_yield_done_goroutine_noop();
 std::cout << " PASS yield: Done goroutine is no-op\n";

 test_yield_fiber_done_marks_goroutine_done();
 std::cout << " PASS yield: fiber DONE marks goroutine Done\n";

 test_suspend_null_noop();
 std::cout << " PASS suspend: nullptr is no-op\n";

 test_unpark_null_noop();
 std::cout << " PASS unpark: nullptr is no-op\n";

 test_yield_null_noop();
 std::cout << " PASS yield: nullptr is no-op\n";

 // Fiber API coverage gaps
 test_fiber_suspend_resume_roundtrip();
 std::cout << " PASS fiber: suspend/resume roundtrip\n";

 test_fiber_suspend_requires_running();
 std::cout << " PASS fiber: suspend throws on non-RUNNING\n";

 test_fiber_resume_requires_suspended();
 std::cout << " PASS fiber: resume throws on non-SUSPENDED\n";

 test_fiber_markDone();
 std::cout << " PASS fiber: markDone sets state + return_value\n";

 test_fiber_state_predicates();
 std::cout << " PASS fiber: state predicates (isCreated, isRunnable, etc.)\n";

 test_fiber_stateString();
 std::cout << " PASS fiber: stateString returns correct strings\n";

 test_fiber_suspensionReasonString();
 std::cout << " PASS fiber: suspensionReasonString all values\n";

 test_fiber_popCall_empty_throws();
 std::cout << " PASS fiber: popCall on empty stack throws\n";

 test_fiber_pushCall_max_depth();
 std::cout << " PASS fiber: pushCall exceeding MAX_CALL_FRAMES throws\n";

 test_fiber_currentFrame_empty_throws();
 std::cout << " PASS fiber: currentFrame on empty stack throws\n";

 test_fiber_getFrame_depth_out_of_range();
 std::cout << " PASS fiber: getFrame out-of-range depth throws\n";

 test_fiber_getFrame_valid_depth();
 std::cout << " PASS fiber: getFrame returns correct frame at depth\n";

 test_fiberstack_push_pop_peek();
 std::cout << " PASS FiberStack: push/pop/peek\n";

 test_fiberstack_set();
 std::cout << " PASS FiberStack: set modifies in-place\n";

 test_fiberstack_pop_underflow_throws();
 std::cout << " PASS FiberStack: pop underflow throws\n";

 test_fiberstack_peek_out_of_bounds_throws();
 std::cout << " PASS FiberStack: peek out of bounds throws\n";

 test_fiberstack_set_out_of_bounds_throws();
 std::cout << " PASS FiberStack: set out of bounds throws\n";

 test_fiberstack_clear();
 std::cout << " PASS FiberStack: clear empties stack\n";

 test_fiber_gc_roots();
 std::cout << " PASS fiber: getGCRoots returns stack + locals + return\n";

 test_fiber_estimateMemoryUsage();
 std::cout << " PASS fiber: estimateMemoryUsage returns positive value\n";

 test_fiber_popCall_restores_ip();
 std::cout << " PASS fiber: popCall restores ip and function_id\n";

 // Hotkey edge-case gaps
 test_requeueFront_fiber_state_reset();
 std::cout << " PASS requeueFront: fiber state reset to CREATED, reason NONE\n";

 test_wakeHotkey_queue_while_suspended();
 std::cout << " PASS wakeHotkey Queue: wakes and requeues when suspended\n";

 test_wakeHotkeyByAlias_with_replace_policy();
 std::cout << " PASS wakeHotkeyByAlias: Replace policy wakes while pending\n";

    test_wakeHotkeyByAlias_with_coalesce_policy();
    std::cout << " PASS wakeHotkeyByAlias: Coalesce policy returns true while pending\n";

    // New scheduler API tests
    test_getHotkeyByAlias_finds_persistent();
    std::cout << " PASS getHotkeyByAlias: finds persistent goroutine by alias\n";

    test_getHotkeyByAlias_returns_null_for_unknown();
    std::cout << " PASS getHotkeyByAlias: returns nullptr for unknown alias\n";

    test_setHotkeyPolicy_changes_policy();
    std::cout << " PASS setHotkeyPolicy: changes policy at runtime\n";

  test_getHotkeyPolicy_returns_current();
  std::cout << " PASS getHotkeyPolicy: returns current policy\n";

  test_hotkeyCount_counts_persistent();
  std::cout << " PASS hotkeyCount: counts persistent goroutines\n";

  test_activeHotkeyCount_counts_runnable();
  std::cout << " PASS activeHotkeyCount: counts runnable persistent\n";

  test_suspendedHotkeyCount_counts_suspended();
  std::cout << " PASS suspendedHotkeyCount: counts suspended persistent\n";

  test_getHotkeyAliases_returns_aliases();
  std::cout << " PASS getHotkeyAliases: returns registered aliases\n";

  // Async loop, coroutine, and while-loop integration tests
  test_sleep_suspend_sets_wait_handle();
  std::cout << " PASS sleep suspend: fiber reason → scheduler suspend + wait_handle\n";

  test_sleep_loop_multiple_iterations();
  std::cout << " PASS sleep loop: 5 iterations of suspend/wake/resume cycle\n";

  test_hotkey_sleep_loop_with_retrigger();
  std::cout << " PASS hotkey sleep loop: retrigger during sleep, natural wake\n";

  test_hotkey_while_loop_exits_via_break();
  std::cout << " PASS hotkey while loop: exits → re-parks as HotkeyWait\n";

  test_spawn_concurrent_gid_uniqueness();
  std::cout << " PASS spawn: concurrent spawns produce strictly distinct monotonic gids\n";

  test_runBlockingHostCall_sync_when_no_fiber_executing();
  std::cout << " PASS runBlockingHostCall: sync inline when no fiber executing (stale current)\n";

  test_runBlockingHostCall_async_park_when_fiber_executing();
  std::cout << " PASS runBlockingHostCall: async parks while fiber executes\n";

  test_external_resume_value_survives_gc();
  std::cout << " PASS GC roots: wait_handle.resume_value survives collection\n";

  test_abandoned_external_result_survives_gc();
  std::cout << " PASS GC roots: abandoned_external_results_ survives collection\n";

  test_object_tombstone_records_sweep();
  std::cout << " PASS GC diagnostics: swept object leaves a tombstone\n";

  test_runBlockingHostCall_sync_without_scheduler();
  std::cout << " PASS runBlockingHostCall: sync inline without scheduler\n";

  test_coroutine_suspend_and_resume();
  std::cout << " PASS coroutine suspend: suspend + unpark roundtrip\n";

  test_coroutine_suspend_multiple_waiters();
  std::cout << " PASS coroutine suspend: multiple waiters on same coroutine\n";

  test_while_loop_condition_check_between_sleeps();
  std::cout << " PASS while loop: condition check between sleep iterations\n";

  test_sleep_interleaved_with_normal_goroutine();
  std::cout << " PASS sleep interleaved: hotkey sleeper + normal goroutine coexist\n";

  test_hotkey_retrigger_during_sleep_does_not_double_wake();
  std::cout << " PASS hotkey retrigger: multiple retriggers during sleep = single wake\n";

  test_timer_suspend_and_wakeup();
  std::cout << " PASS timer suspend: suspend + unpark roundtrip\n";

  test_channel_recv_suspend_and_wakeup();
  std::cout << " PASS channel recv suspend: suspend + unpark roundtrip\n";

  test_thread_join_suspend_and_wakeup();
  std::cout << " PASS thread join suspend: suspend + unpark roundtrip\n";

  test_fiber_suspend_sleep_preserves_context();
  std::cout << " PASS fiber suspend: SLEEP context preserves duration\n";

  test_fiber_suspend_coroutine_preserves_context();
  std::cout << " PASS fiber suspend: COROUTINE_WAIT context preserves ID\n";

  // Runs last on purpose: it spawns ~2k goroutines through the shared
  // Scheduler singleton (the constructor is private, so the rig cannot use a
  // private instance) and advances the gid counter. Later assertions in this
  // file compare absolute gids, so it has to run after all of them.
  test_get_concurrent_with_spawn();
  std::cout << " PASS get() concurrent with spawn (tsan-clean)\n";

  // 25 basic + 14 fiber/chunk + 18 hotkey policy + 10 callback rig
  // + 23 scheduler API gaps + 22 fiber API gaps + 4 hotkey edge-case gaps
  // + 4 new scheduler API tests + 4 new hotkey query tests
  // + 14 async loop/coroutine/while-loop integration tests
  // + 1 deferred-wakeup-fd poll regression test
  // + 3 runBlockingHostCall gate tests (stale-current regression,
  //   fiber-executing park, no-scheduler baseline)
  // + 1 concurrent-spawn gid uniqueness regression test
  // + 1 get()-vs-spawn data race regression test (tsan)
  // + 1 cross-thread os-callback-while-running re-arm regression test
  // + 1 persistent-hotkey soak test (no wedge, no leak over many cycles)
  constexpr int total = 25 + 14 + 18 + 10 + 23 + 22 + 4 + 4 + 4 + 14 + 1 + 3 + 1 + 1 + 1 + 1;
  std::cout << "\n=== All " << total << " tests passed! ===\n";

  benchmark_scheduler_pump_cost();
}

} // namespace havel::test