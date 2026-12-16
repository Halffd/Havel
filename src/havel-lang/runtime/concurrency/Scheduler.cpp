#include "Scheduler.hpp"
#include "Fiber.hpp"
#include "../../../utils/Logger.hpp"
#include "utils/DebugFlags.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#ifndef _WIN32
#include <sys/eventfd.h>
#include <unistd.h>
#include <cstring>
#endif

namespace havel::compiler {

static Scheduler *g_scheduler_instance = nullptr;
static std::once_flag g_scheduler_once;

static thread_local bool g_in_conditional_hotkey_eval = false;

Scheduler &Scheduler::instance() {
  std::call_once(g_scheduler_once, []() { g_scheduler_instance = new Scheduler(); });
  return *g_scheduler_instance;
}


Scheduler::Scheduler() {
#ifndef _WIN32
  deferred_wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (deferred_wakeup_fd_ < 0) {
    havel::warning("[Scheduler] Failed to create deferred wakeup eventfd: {}", strerror(errno));
  }
#endif
}

Scheduler::~Scheduler() {
#ifndef _WIN32
  if (deferred_wakeup_fd_ >= 0) {
    close(deferred_wakeup_fd_);
    deferred_wakeup_fd_ = -1;
  }
#endif
  stop();
  cleanupDoneGoroutines();
}

Scheduler::Goroutine::~Goroutine() {
  if (fiber && owns_fiber) {
    delete fiber;
  }
}

uint32_t Scheduler::spawn(Value callable, const std::vector<Value> &args, const std::string &name,
                          FiberPriority priority) {
  auto g = std::make_unique<Scheduler::Goroutine>(next_goroutine_id_++, name, priority);
  g->callable = callable;
  g->hotkey_callable = callable;
  g->state = GoroutineState::Created;
  g->max_instructions_per_tick =
      (priority == FiberPriority::HOTKEY) ? hotkey_tick_instructions_ : default_tick_instructions_;

  // Pre-resolve function_id/closure_id for diagnostics and the legacy Fiber
  // constructor (which expects an initial function index). The authoritative
  // resolution happens in VM::startGoroutineCall via `callable` itself.
  uint32_t init_function_id = 0;
  if (callable.isFunctionObjId()) {
    init_function_id = callable.asFunctionObjId();
    g->function_id = init_function_id;
    g->closure_id = 0;
  } else if (callable.isClosureId()) {
    g->closure_id = callable.asClosureId();
    // init_function_id stays 0 - the VM will resolve it from the closure
    // at startGoroutineCall time. The Fiber constructor only needs an
    // initial marker; startGoroutineCall replaces the frame anyway.
  }

  if (debugging::debug_io)
    ::havel::debug("[Scheduler] SPAWN: gid={} name='{}' callable_kind={} priority={}", g->id, name,
                   callable.isClosureId()       ? "closure"
                   : callable.isFunctionObjId() ? "function"
                                                : "other",
                   (int)priority);

  g->fiber = new Fiber(g->id, init_function_id, 0, name);
  if (g->closure_id > 0) {
    auto &frame = g->fiber->currentFrame();
    frame.closure_id = g->closure_id;
    frame.arg_count = static_cast<uint32_t>(args.size());
  }

  g->locals = args;

  for (const auto &arg : args) {
    g->fiber->stack.push(arg);
  }

  uint32_t g_id = g->id;

  // Lock in consistent order: priority_mutex_ first, then goroutines_mutex_
  {
    std::lock_guard plock(priority_mutex_);
    std::lock_guard glock(goroutines_mutex_);
    goroutines_[g_id] = std::move(g);
    if (priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_front(goroutines_[g_id].get());
      if (debugging::debug_io)
        ::havel::debug("[Scheduler] [PUSH FRONT] gid={} name='{}' priority=HOTKEY", g_id, name);
    } else if (priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(goroutines_[g_id].get());
      if (debugging::debug_io)
        ::havel::debug("[Scheduler] [PUSH BACK] gid={} name='{}' priority=BACKGROUND", g_id, name);
    } else {
      runnable_queue_.push_back(goroutines_[g_id].get());
      if (debugging::debug_io)
        ::havel::debug("[Scheduler] [PUSH BACK] gid={} name='{}' priority=NORMAL", g_id, name);
    }
  }

  return g_id;
}

Scheduler::Goroutine *Scheduler::current() {
  return current_.load(std::memory_order_acquire);
}

Scheduler::Goroutine *Scheduler::get(uint32_t id) {
  // goroutines_ is mutated under goroutines_mutex_ by spawn(),
  // registerGoroutine(), registerMainGoroutine() and cleanupDoneGoroutines()
  // (which erases). Every other reader in this file takes the lock; this one
  // did not, so a concurrent spawn's insert/rehash raced this find() and it is
  // reachable: EventListener::DispatchHotkeyCallback dispatches each hotkey
  // press on a detached thread, InputBridge's OS callback defers through
  // deferToVM (no thread guard), and the deferred lambda calls get() on the io
  // thread while the vm thread can be inside spawn() from a host function.
  // Confirmed with ThreadSanitizer before the lock was added: 6 data races,
  // read at Scheduler.cpp:127/129 vs write at Scheduler.cpp:106.
  //
  // The returned Goroutine* is still only valid while the goroutine is in the
  // map. Callers use it for persistent hotkey goroutines, which never reach
  // Done and are therefore never erased.
  std::lock_guard lock(goroutines_mutex_);
  auto it = goroutines_.find(id);
  if (it != goroutines_.end()) {
    return it->second.get();
  }
  return nullptr;
}

void Scheduler::registerMainGoroutine(Goroutine *g) {
  if (!g)
    return;
  {
    std::lock_guard glock(goroutines_mutex_);
    // If there's already a goroutine with ID 1, replace it
    goroutines_[1] = std::unique_ptr<Goroutine>(g);
  }
  // Add to runnable queue under priority_mutex_ (queue mutation must not
  // race the EventListener-thread reads in hasRunnableFibers()/runnableCount()).
  {
    std::lock_guard plock(priority_mutex_);
    runnable_queue_.push_back(g);
  }
}

void Scheduler::registerGoroutine(Goroutine *g) {
  if (!g)
    return;
  std::lock_guard lock(goroutines_mutex_);
  goroutines_[g->id] = std::unique_ptr<Goroutine>(g);
}

Scheduler::Goroutine *Scheduler::pickNext() {
  Goroutine *result = nullptr;

  // Priority order: hotkey → normal → background
  // Each queue: rotate non-runnable entries to back instead of discarding.
  // This prevents goroutines from being lost if the state changes between
  // enqueue and pickNext (e.g. suspend() while still in queue).
  auto popRunnable = [&](std::deque<Goroutine *> &q) -> Goroutine * {
    size_t limit = q.size();
    for (size_t i = 0; i < limit && !q.empty(); i++) {
      auto *g = q.front();
      q.pop_front();
      if (!g)
        continue;
      // UAF defense: cleanupDoneGoroutines purges queue entries before
      // erasing the Goroutine. If we ever pop a Done goroutine here, a
      // purge was skipped - log loudly with timestamp so we can match
      // it against [ERASE] entries to confirm queue poisoning.
      if (g->state == GoroutineState::Done) {
        auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
        ::havel::warning(
            "[Scheduler] [POP-DONE] gid={} t={} from queue (queue poisoning suspected)", g->id,
            now_ns);
        continue;
      }
      // NOTE: Do NOT mark goroutine as Done based on fiber->state == DONE here.
      // Fibers in infinite loops (loop { ... }) may temporarily show DONE
      // during yield/suspend transitions. Goroutine completion is handled
      // by the VM's execute loop when the fiber actually returns.
      if (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created) {
        return g;
      }
      // Non-runnable but not garbage: rotate to back
      q.push_back(g);
    }
    return nullptr;
  };

  {
    std::lock_guard lock(priority_mutex_);
    result = popRunnable(hotkey_queue_);
    if (!result)
      result = popRunnable(runnable_queue_);
    if (!result)
      result = popRunnable(background_queue_);
  }

  if (result) {
    if (result->state == GoroutineState::Done) {
      // Raced with markGoroutineDone - skip. popRunnable already
      // filters Done entries (lines 145-150), but the state can
      // flip between its check and here.
      result = nullptr;
    } else {
      {
        std::lock_guard glock(goroutines_mutex_);
        assert(goroutines_.count(result->id) == 1);
      }
      // NOTE: Do NOT clear wait_handle here - it carries resume_value for
      // channel operations. The resume logic in HavelEngine consumes it
      // and clears it after use.
      // result->wait_handle.clear();  // REMOVED
      current_.store(result, std::memory_order_release);
      if (debugging::debug_io) {
        auto queue_delay_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - result->queued_at)
                                  .count();
        ::havel::debug("[Scheduler] [RUN] gid={} name='{}' state={} queue_delay={}us", result->id,
                       result->name, (int)result->state.load(), queue_delay_us);
      }
    }
  }
  return result;
}

void Scheduler::suspend(Scheduler::Goroutine *g, SuspensionReason reason) {
  if (!g)
    return;

  if (g->state == GoroutineState::Done)
    return;

  g->state = GoroutineState::Suspended;
  g->suspension_reason.store(reason, std::memory_order_release);

  // Remove from queues immediately since it's no longer runnable.
  // Must hold priority_mutex_ to satisfy removeFromQueues contract and
  // to serialize against pickNext() / requeueFront() / hasRunnableFibers()
  // running on the VM thread. Without the lock, a concurrent pickNext()
  // could observe a half-removed entry or rotate it to back, leaving the
  // goroutine in the queue as Suspended (queue inflation root cause).
  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
  }
}

void Scheduler::unpark(Scheduler::Goroutine *g) {
  if (!g)
    return;

  if (g->state != GoroutineState::Suspended) {
    return;
  }

  g->state = GoroutineState::Runnable;
  g->suspension_reason.store(SuspensionReason::None, std::memory_order_release);
  // NOTE: Do NOT clear wait_handle here - it carries resume_value for channel
  // operations. The resume logic in HavelEngine consumes it and the next
  // suspension will overwrite it.
  // g->wait_handle.clear();  // REMOVED: was losing channel resume_value

  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_back(g);
      ::havel::debug("[Scheduler] [UNPARK] gid={} name='{}' to HOTKEY queue", g->id, g->name);
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(g);
      ::havel::debug("[Scheduler] [UNPARK] gid={} name='{}' to BACKGROUND queue", g->id, g->name);
    } else {
      runnable_queue_.push_back(g);
      ::havel::debug("[Scheduler] [UNPARK] gid={} name='{}' to RUNNABLE queue", g->id, g->name);
    }
  }
  notifyWakeup();
}

Scheduler::Goroutine *Scheduler::findGoroutineByWaitTarget(AwaitableType type, uint32_t target_id) {
  std::lock_guard lock(goroutines_mutex_);
  for (auto &[id, g] : goroutines_) {
    if (g->state == GoroutineState::Suspended && g->wait_handle.type == type &&
        g->wait_handle.target_id == target_id) {
      return g.get();
    }
  }
  return nullptr;
}

void Scheduler::publishCompletion(Goroutine *completed, Value result) {
  if (!completed)
    return;

  {
    std::lock_guard lock(completed->completion_mutex_);
    completed->completion_result = result;
    completed->has_completion_result = true;
  }

  // Wake every goroutine parked on a join of this one. There can be more
  // than one waiter (several goroutines may join the same target), so this
  // collects all of them instead of stopping at the first.
  std::vector<Goroutine *> waiters;
  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      if (g->state != GoroutineState::Suspended)
        continue;
      std::lock_guard wlock(g->wait_handle_mutex_);
      if (g->wait_handle.type == AwaitableType::THREAD_JOIN &&
          g->wait_handle.target_id == completed->id) {
        waiters.push_back(g.get());
      }
    }
  }

  for (Goroutine *waiter : waiters) {
    {
      std::lock_guard wlock(waiter->wait_handle_mutex_);
      waiter->wait_handle.resume_value = result;
    }
    unpark(waiter);
  }
}

bool Scheduler::readCompletion(Goroutine *g, Value &out) const {
  if (!g)
    return false;
  std::lock_guard lock(g->completion_mutex_);
  if (!g->has_completion_result)
    return false;
  out = g->completion_result;
  return true;
}

Scheduler::Goroutine *Scheduler::findGoroutineByFiber(Fiber *fiber) {
  if (!fiber)
    return nullptr;
  std::lock_guard lock(goroutines_mutex_);
  for (auto &[id, g] : goroutines_) {
    if (g->fiber == fiber) {
      return g.get();
    }
  }
  return nullptr;
}

void Scheduler::forEachConditionalHotkey(std::function<void(Goroutine *)> fn) {
  if (g_in_conditional_hotkey_eval) {
    return;
  }
  g_in_conditional_hotkey_eval = true;
  // RAII reset: any exception (or early return path inside fn) MUST release
  // the flag, otherwise wakeSleepingGoroutines() early-returns forever
  // (line in wakeSleepingGoroutines checking g_in_conditional_hotkey_eval)
  // and sleeping goroutines are never promoted back to Runnable. This
  // produces the "ready-but-unpromoted sleeper" stall where the scheduler
  // spins pickNext->nullptr->cleanup->0 between event ticks while a
  // sleeper's deadline has already passed.
  auto reset_flag = [](bool *flag) { *flag = false; };
  std::unique_ptr<bool, decltype(reset_flag)> guard(&g_in_conditional_hotkey_eval, reset_flag);

  std::vector<Goroutine *> candidates;
  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      if (g && g->hotkey_condition_callback_id != 0) {
        candidates.push_back(g.get());
      }
    }
  }
  for (auto *g : candidates) {
    fn(g);
  }
}

void Scheduler::forEachGoroutine(std::function<void(Goroutine *)> fn) {
  std::lock_guard lock(goroutines_mutex_);
  for (auto &[id, g] : goroutines_) {
    if (g)
      fn(g.get());
  }
}

std::vector<Value> Scheduler::getGCRoots() const {
  std::vector<Value> roots;
  // Abandoned external results (async host-call completions whose goroutine
  // lookup failed) are held for a later sweep; until then this map is their
  // ONLY owner, so an untraced entry would be collected before delivery.
  // Lock order abandoned -> goroutines matches sweepAbandonedExternals().
  {
    std::lock_guard alock(abandoned_external_mutex_);
    for (const auto &[token, v] : abandoned_external_results_) {
      if (!v.isNull())
        roots.push_back(v);
    }
  }
  std::lock_guard lock(goroutines_mutex_);
  for (const auto &[id, g] : goroutines_) {
    if (!g)
      continue;
    // Primary callable - the goroutine's function/closure identity.
    // Without this root, the closure can be GC-collected while the
    // goroutine is queued (not yet executing on the VM stack).
    if (!g->callable.isNull())
      roots.push_back(g->callable);
    // Hotkey arm - the version to re-run on each trigger. Separate
    // from callable because hotkeys can swap their callback at runtime.
    if (!g->hotkey_callable.isNull())
      roots.push_back(g->hotkey_callable);
    // Stack values (used at spawn, then fiber takes over)
    for (const Value &v : g->stack) {
      roots.push_back(v);
    }
    // Local variables (used at spawn, then fiber takes over)
    for (const Value &v : g->locals) {
      roots.push_back(v);
    }
    // Hotkey args
    for (const Value &v : g->hotkey_args) {
      roots.push_back(v);
    }
    // Pending async host-call result: between resumeExternalWithValue()
    // stashing the value and the next dispatch swapping it onto the fiber
    // stack, this slot is the ONLY reference. A collection landing in that
    // window freed the object while it was still parked -> the resumed
    // lambda then hit "OBJECT_GET unknown object id" (user's hotkeys0.3.hv
    // window.active() goroutine, 2026-12-15).
    {
      std::lock_guard wm(g->wait_handle_mutex_);
      if (!g->wait_handle.resume_value.isNull())
        roots.push_back(g->wait_handle.resume_value);
    }
    // Fiber state (holds actual execution state when running/suspended)
    if (g->fiber && g->fiber->state != FiberState::DONE) {
      auto fiber_roots = g->fiber->getGCRoots();
      roots.insert(roots.end(), fiber_roots.begin(), fiber_roots.end());
    }
  }
  return roots;
}

void Scheduler::start() {
  running_.store(true);
  shutdown_.store(false);
}

void Scheduler::stop() {
  shutdown_.store(true);
  running_.store(false);

  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      g->state = GoroutineState::Done;
    }
  }

  // Clean up all Done goroutines
  cleanupDoneGoroutines();
}

void Scheduler::waitAll() {
  while (running_.load()) {
    size_t active = 0;
    {
      std::lock_guard lock(goroutines_mutex_);
      for (const auto &[id, g] : goroutines_) {
        if (g->state != GoroutineState::Done) {
          active++;
        }
      }
    }

    if (active == 0) {
      break;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

size_t Scheduler::goroutineCount() const {
  std::lock_guard lock(goroutines_mutex_);
  return goroutines_.size();
}

size_t Scheduler::runnableCount() const {
  std::lock_guard lock(priority_mutex_);
  size_t count = 0;
  for (auto *g : hotkey_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      count++;
  }
  for (auto *g : runnable_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      count++;
  }
  for (auto *g : background_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      count++;
  }
  return count;
}

size_t Scheduler::suspendedCount() const {
  std::lock_guard lock(goroutines_mutex_);
  size_t count = 0;
  for (const auto &[id, g] : goroutines_) {
    if (g->state == GoroutineState::Suspended) {
      count++;
    }
  }
  return count;
}

size_t Scheduler::suspendedAwaitingResume() const {
  std::lock_guard lock(goroutines_mutex_);
  size_t count = 0;
  for (const auto &[id, g] : goroutines_) {
    if (!g || g->state != GoroutineState::Suspended)
      continue;
    if (g->persistent)
      continue; // hotkey/update: parked by design
    bool awaiting;
    {
      std::lock_guard wm(g->wait_handle_mutex_);
      awaiting = g->wait_handle.awaiting_event();
    }
    if (awaiting)
      ++count;
  }
  return count;
}

bool Scheduler::hasStallIndicator() const {
  std::lock_guard lock(goroutines_mutex_);
  auto now = std::chrono::steady_clock::now();
  for (const auto &[id, g] : goroutines_) {
    if (!g || g->state.load(std::memory_order_acquire) != GoroutineState::Suspended)
      continue;
    if (g->persistent)
      continue; // hotkey/update: parked by design, woken by wakeHotkey
    // Overdue sleeper: wakeSleepingGoroutines should have promoted it.
    {
      std::lock_guard wm(g->wait_handle_mutex_);
      if (g->wait_handle.type == AwaitableType::SLEEP &&
          g->wait_handle.deadline != std::chrono::steady_clock::time_point{} &&
          g->wait_handle.deadline < now)
        return true;
      // Parked with NO wait target and NO sleep: nothing will ever wake
      // it (the lost-FFI-resume shape). HotkeyWait parked goroutines are
      // persistent (excluded above); a non-persistent HotkeyWait would
      // be anomalous, so count it too.
      if (g->wait_handle.type == AwaitableType::NONE) {
        auto sr = g->suspension_reason.load(std::memory_order_acquire);
        if (sr == SuspensionReason::None || sr == SuspensionReason::HotkeyWait)
          return true;
      }
    }
  }
  return false;
}

bool Scheduler::hasHotkeyWaitSuspended() const {
  std::lock_guard lock(goroutines_mutex_);
  for (const auto &[id, g] : goroutines_) {
    if (g->state == GoroutineState::Suspended &&
        g->suspension_reason.load(std::memory_order_acquire) == SuspensionReason::HotkeyWait) {
      return true;
    }
  }
  return false;
}

void Scheduler::attachFiber(uint32_t goroutine_id, Fiber *fiber) {
  std::lock_guard lock(goroutines_mutex_);
  auto it = goroutines_.find(goroutine_id);
  if (it != goroutines_.end()) {
    it->second->fiber = fiber;
  }
}

void Scheduler::yield(Goroutine *g) {
  if (!g)
    return;
  // Every Done transition goes through markGoroutineDone(): it stores with
  // release ordering AND purges the run queues under priority_mutex_. The
  // previous bare state write left the goroutine's raw pointer sitting in a
  // queue for whatever pass came next to rotate past (or, if the pointer was
  // popped in that window, to use after the cleanup pass erased the map
  // entry).
  if (g->state.load(std::memory_order_acquire) == GoroutineState::Done)
    return;
  if (g->fiber && g->fiber->state == FiberState::DONE) {
    markGoroutineDone(g);
    return;
  }
  g->state.store(GoroutineState::Runnable, std::memory_order_release);

  {
    // removeFromQueues contract: caller holds priority_mutex_ (asserted
    // inside via priority_mutex_owned()).
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_back(g);
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(g);
    } else {
      runnable_queue_.push_back(g);
    }
  }
}

void Scheduler::yieldCurrentAndCheckTimers() {
  Goroutine *g = current_.load(std::memory_order_acquire);
  if (!g)
    return;
  // Same discipline as yield(): Done transitions via markGoroutineDone so
  // the queue purge happens with the state store, not two passes later.
  if (g->state.load(std::memory_order_acquire) == GoroutineState::Done)
    return;
  if (g->fiber && g->fiber->state == FiberState::DONE) {
    markGoroutineDone(g);
    clearCurrent();
    return;
  }
  g->state.store(GoroutineState::Runnable, std::memory_order_release);

  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_back(g);
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(g);
    } else {
      runnable_queue_.push_back(g);
    }
  }
  clearCurrent();
}

void Scheduler::clearCurrent() {
  current_.store(nullptr, std::memory_order_release);
}

void Scheduler::incrementNextGoroutineId() {
  ++next_goroutine_id_;
}

void Scheduler::addActionFiber(Fiber *fiber, FiberPriority priority) {
  if (!fiber)
    return;

  auto g = std::make_unique<Scheduler::Goroutine>(fiber->id, fiber->name, priority);

  g->function_id = fiber->current_function_id;
  g->state = GoroutineState::Runnable;
  g->fiber = fiber;

  uint32_t g_id = g->id;
  {
    std::lock_guard lock(goroutines_mutex_);
    goroutines_[g_id] = std::move(g);
  }
  {
    // Hotkey fibers are prepended for immediate execution
    std::lock_guard lock(priority_mutex_);
    if (priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_front(goroutines_[g_id].get());
    } else if (priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(goroutines_[g_id].get());
    } else {
      runnable_queue_.push_back(goroutines_[g_id].get());
    }
  }
}

void Scheduler::enqueue(Goroutine *g) {
  if (!g || g->state == GoroutineState::Done)
    return;
  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_back(g);
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_back(g);
    } else {
      runnable_queue_.push_back(g);
    }
  }
  notifyWakeup();
}

// Put a goroutine back on its priority queue WITHOUT changing its state.
// yield() would promote Created to Runnable, and the pump dispatches a
// Created goroutine through startGoroutineCall() (which resolves the chunk
// and locals) rather than loadFiberStatePublic(). A persistent hotkey sits in
// Created from requeueFront() until its body finishes, so a second pick in
// the same pass has to put it back exactly as it was.
void Scheduler::requeuePreservingState(Goroutine *g) {
  if (!g)
    return;
  if (g->state == GoroutineState::Done)
    return;
  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    g->queued_at = std::chrono::steady_clock::now();
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_front(g);
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_front(g);
    } else {
      runnable_queue_.push_front(g);
    }
  }
  notifyWakeup();
}

void Scheduler::requeueFront(Goroutine *g) {
  if (!g)
    return;
  // Defense in depth: a Done goroutine must not be resurrected. Persistent
  // hotkey goroutines cycle Ready->Running->Suspended(HotkeyWait) and never
  // reach Done; a Done goroutine here means a non-persistent goroutine whose
  // fiber has exited. Re-arming it would push a stale pointer into the run
  // queues. The primary guard is in wakeHotkey(); this is a backstop.
  if (g->state == GoroutineState::Done) {
    ::havel::warn("[Scheduler] requeueFront: gid={} state=Done -> refusing to requeue", g->id);
    return;
  }
  g->state = GoroutineState::Created;
  g->suspension_reason.store(SuspensionReason::None, std::memory_order_release);
  g->hotkey_retrigger.store(false, std::memory_order_release);
  {
    g->wait_handle.clear();
  }
  g->ip = 0;
  g->stack.clear();
  g->locals.clear();
  g->stack.reserve(64);
  if (g->persistent && !g->hotkey_args.empty()) {
    g->locals.reserve(g->hotkey_args.size());
    g->locals = g->hotkey_args;
    g->stack.reserve(g->hotkey_args.size());
    for (const auto &arg : g->hotkey_args) {
      g->stack.push_back(arg);
    }
    // Restore callable identity for the next run. VM::startGoroutineCall
    // resolves function_id/closure_id/chunk from this Value at resume time.
    g->callable = g->hotkey_callable;
  }
  if (g->fiber) {
    g->fiber->stack.clear();
    g->fiber->call_stack.clear();
    g->fiber->stack.reserve(64);
    g->fiber->call_stack.reserve(4);
    if (g->persistent && !g->hotkey_args.empty()) {
      g->fiber->stack.reserve(g->hotkey_args.size());
      for (const auto &arg : g->hotkey_args) {
        g->fiber->stack.push(arg);
      }
      // Push a placeholder frame. startGoroutineCall replaces it on resume
      // with the real (function_id, chunk) derived from g->callable.
      uint32_t placeholder_fn = 0;
      if (g->callable.isFunctionObjId()) {
        placeholder_fn = g->callable.asFunctionObjId();
      } else if (g->callable.isClosureId()) {
        // Will be resolved by VM at resume time; use 0 to signal "unknown
        // until startGoroutineCall fills it in".
        placeholder_fn = 0;
      }
      g->fiber->pushCall(placeholder_fn, static_cast<uint32_t>(g->hotkey_args.size()), nullptr);
      auto &frame = g->fiber->currentFrame();
      frame.closure_id = g->callable.isClosureId() ? g->callable.asClosureId() : 0;
    }
    g->fiber->state = FiberState::CREATED;
    g->fiber->suspended_reason = ::havel::compiler::SuspensionReason::NONE;
  }
  ::havel::debug("[Scheduler] requeueFront: gid={} persistent={} fn={} closure={} priority={}",
                 g->id, g->persistent, g->function_id, g->closure_id,
                 static_cast<int>(g->priority));
  {
    std::lock_guard lock(priority_mutex_);
    removeFromQueues(g);
    g->queued_at = std::chrono::steady_clock::now();
    if (g->priority == FiberPriority::HOTKEY) {
      hotkey_queue_.push_front(g);
      ::havel::debug("[Scheduler] requeueFront: gid={} pushed to HOTKEY queue (size={})", g->id,
                     hotkey_queue_.size());
    } else if (g->priority == FiberPriority::BACKGROUND) {
      background_queue_.push_front(g);
      ::havel::debug("[Scheduler] requeueFront: gid={} pushed to BACKGROUND queue (size={})", g->id,
                     background_queue_.size());
    } else {
      runnable_queue_.push_front(g);
      ::havel::debug("[Scheduler] requeueFront: gid={} pushed to RUNNABLE queue (size={})", g->id,
                     runnable_queue_.size());
    }
  }
  notifyWakeup();
}

// Wake a persistent hotkey goroutine on trigger
//
// This function implements the hotkey scheduling policy and the hotkey_retrigger flag contract.
// The flag is a cross-thread signaling mechanism:
//   - Scheduler thread: sets flag when new trigger arrives during execution
//   - VM thread: reads and clears flag at end of each hotkey body iteration
//
// See Goroutine::hotkey_retrigger documentation for full contract details.
//
// @param g Persistent goroutine to wake
// @param newArgs Optional new arguments for the trigger
// @return true if successfully queued (g->persistent || idle state), false if dropped
bool Scheduler::wakeHotkey(Goroutine *g, const std::vector<Value> &newArgs, const char *caller) {
  if (!g)
    return false;

  // Done goroutines must never be re-enqueued. Persistent hotkey goroutines
  // never reach Done (handleReturned re-suspends them as HotkeyWait), so a
  // Done state here means a non-persistent goroutine that finished and is
  // awaiting cleanupDoneGoroutines(). Re-enqueuing it would poison the run
  // queues and trip the UAF assertion in pickNext(). See Scheduler.cpp:173.
  if (g->state == GoroutineState::Done) {
    ::havel::debug(
        "[Scheduler] wakeHotkey: gid={} state=Done -> ignoring trigger (awaiting cleanup)", g->id);
    return false;
  }

  bool isPending = (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created ||
                    g->state == GoroutineState::Running);

  ::havel::debug(
      "[Scheduler] wakeHotkey: gid={} alias='{}' state={} policy={} isPending={} caller={}", g->id,
      g->hotkey_alias, static_cast<int>(g->state.load()), static_cast<int>(g->hotkey_policy),
      isPending, caller ? caller : "?");

  // Drop policy coalesces triggers arriving WHILE the goroutine is queued or
  // running (isPending). A goroutine parked in Suspended+HotkeyWait is idle,
  // NOT pending: it is awaiting its next trigger and must be woken by it.
  // Treating parked as pending (regression 0d576573) made isHotkeyPending()
  // return true for every idle persistent hotkey, so the Drop pre-check in
  // ModularHostBridges dropped the trigger before wakeHotkey was ever called
  // and the hotkey never fired. Bursty input is still coalesced: while the
  // hotkey body executes (100ms+ for slow bodies), state is Running and
  // redundant triggers are dropped here.
  //
  // Resolved before the Running guard below, so Drop keeps dropping even when
  // the body is executing: the trigger is discarded and only a persistent
  // goroutine reports it as accepted (it re-arms on its own).
  if (g->hotkey_policy == HotkeyPolicy::Drop && isPending) {
    return g->persistent;
  }

  // Running is owned exclusively by the VM thread (ExecutionEngine::executeFrame
  // holds the live fiber for the whole frame; see the comment at the
  // `g->state = Running` assignment). The IO thread must not touch ip, stack,
  // locals, fiber->stack or fiber->call_stack here: requeueFront() resets all
  // of them, which destroys the frame the VM is executing and leaves the
  // pointer pushed into hotkey_queue_ that handleReturned() then parks as
  // Suspended+HotkeyWait - a permanently stuck non-runnable queue entry plus a
  // swallowed trigger.
  //
  // Per the hotkey_retrigger contract (Scheduler.hpp), a trigger that lands on
  // a Running goroutine only records intent; ExecutionEngine::handleReturned()
  // reads the flag on the VM thread after the body finishes and re-queues it
  // there. Coalesce already used this path; Replace and Queue fell through to
  // requeueFront() and corrupted live execution.
  //
  // Queue fidelity note: the flag is a single bit, so a burst of Queue
  // triggers arriving during one long body collapses into a single queued
  // re-run. That is the documented flag semantics, not a new coalescing rule.
  if (g->state == GoroutineState::Running) {
    if (!newArgs.empty()) {
      g->hotkey_args = newArgs;
    }
    g->hotkey_retrigger.store(true, std::memory_order_release);
    return true;
  }

  switch (g->hotkey_policy) {
  case HotkeyPolicy::Drop:
    break;
  case HotkeyPolicy::Replace:
    if (isPending) {
      if (!newArgs.empty()) {
        g->hotkey_args = newArgs;
      }
      requeueFront(g);
      return true;
    }
    break;
  case HotkeyPolicy::Queue:
    if (isPending) {
      if (!newArgs.empty()) {
        g->hotkey_args = newArgs;
      }
      requeueFront(g);
      return true;
    }
    break;
  case HotkeyPolicy::Coalesce:
    // Coalesce: merge multiple triggers into one execution
    // If pending: update args if provided, set retrigger flag, and return
    // If suspended/idle: proceed to normal wake-up below
    if (isPending) {
      // Update args if new ones provided (otherwise keep existing)
      if (!newArgs.empty()) {
        g->hotkey_args = newArgs;
        g->locals = newArgs;
        if (g->fiber) {
          g->fiber->stack.clear();
          for (const auto &arg : newArgs) {
            g->fiber->stack.push(arg);
          }
        }
      }
      g->hotkey_retrigger.store(true, std::memory_order_release);
      return true;
    }
    break;
  }

  if (!newArgs.empty()) {
    g->hotkey_args = newArgs;
  }

  // NOTE: State may change between this check and requeueFront() due to concurrent VM thread.
  // This is safe by design: the hotkey_retrigger flag ensures re-execution happens.
  // If state changes from Suspended→Running before requeueFront(), the flag will be checked
  // by the VM and the goroutine will retrigger at the appropriate point.
  if (g->state == GoroutineState::Suspended) {
    if (g->suspension_reason.load(std::memory_order_acquire) == SuspensionReason::HotkeyWait) {
      // Idle/parked goroutine waiting for next trigger - wake it up
      requeueFront(g);
    } else {
      // Mid-sleep or other suspension - set retrigger flag so the
      // goroutine re-runs after its current suspension resolves
      g->hotkey_retrigger.store(true, std::memory_order_release);
    }
    return true;
  }

  requeueFront(g);
  return true;
}

bool Scheduler::isHotkeyPending(uint32_t gid) const {
  std::lock_guard lock(goroutines_mutex_);
  auto it = goroutines_.find(gid);
  if (it == goroutines_.end())
    return false;
  auto s = it->second->state.load(std::memory_order_acquire);
  // Only goroutines queued or currently executing are "pending". A goroutine
  // parked in Suspended+HotkeyWait is idle and awaiting its next trigger -
  // isHotkeyPending() must return false so the Drop-policy pre-check in
  // ModularHostBridges does not swallow the trigger (regression 0d576573
  // returned true here and hotkeys never fired).
  return s == GoroutineState::Runnable || s == GoroutineState::Created ||
         s == GoroutineState::Running;
}

bool Scheduler::wakeHotkeyByAlias(const std::string &alias) {
  std::vector<Goroutine *> toWake;
  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      if (g && g->persistent && g->hotkey_alias == alias) {
        toWake.push_back(g.get());
      }
    }
  }
  ::havel::debug("[Scheduler] wakeHotkeyByAlias('{}'): found {} persistent goroutines", alias,
                 toWake.size());
  bool found = false;
  for (auto *g : toWake) {
    if (wakeHotkey(g, {}, "wakeHotkeyByAlias"))
      found = true;
  }
  return found;
}

bool Scheduler::resumeExternalWithValue(uint32_t token, Value result) {
  // Complete a fiber-suspending host call: find the goroutine parked on
  // AwaitableType::EXTERNAL with this token, stash the result, unpark.
  // The HavelEngine resume path (loadFiberStatePublic +
  // replaceStackTop(wait_handle.resume_value)) swaps the Pending
  // placeholder for the real value, exactly like channel resumes.
  // No registry: an unmatched token (goroutine gone, script aborted,
  // teardown) is inert and simply drops.
  Goroutine *target = nullptr;
  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g_uptr] : goroutines_) {
      Goroutine *g = g_uptr.get();
      if (!g)
        continue;
      // wait_handle is multi-field; use its mutex per the CAUTION note.
      std::lock_guard wm(g->wait_handle_mutex_);
      if (g->state == GoroutineState::Suspended && g->wait_handle.type == AwaitableType::EXTERNAL &&
          g->wait_handle.target_id == token) {
        g->wait_handle.set_resume_value(std::move(result));
        target = g;
        break;
      }
    }
  }
  if (!target) {
    // No goroutine carries this token right now: either it was really
    // removed (teardown — the stash then lives until the map dies) or
    // it is mid-park and its wait_handle write landed after this scan.
    // Stash for sweepAbandonedExternals() rather than dropping: the
    // drop was the lost-FFI-resume that parked goroutines forever.
    ::havel::debug("[Scheduler] resumeExternalWithValue: token {} "
                   "unmatched - stashing for sweep",
                   token);
    stashAbandonedExternal(token, std::move(result));
    return false;
  }
  ::havel::debug("[Scheduler] resumeExternalWithValue: token {} -> gid={}", token, target->id);
  unpark(target);
  return true;
}

void Scheduler::stashAbandonedExternal(uint32_t token, Value result) {
  std::lock_guard lock(abandoned_external_mutex_);
  // Cap the map: an entry is only revived if a goroutine parks on the
  // exact token again, which effectively never happens for lost tokens
  // (tokens are monotonic). 64 entries is far beyond any real race
  // burst; erase-oldest keeps teardown runs from growing unbounded.
  if (abandoned_external_results_.size() >= 64) {
    abandoned_external_results_.erase(abandoned_external_results_.begin());
  }
  abandoned_external_results_[token] = std::move(result);
}

size_t Scheduler::sweepAbandonedExternals() {
  // Collect matches under goroutines_mutex_, then unpark outside it
  // (unpark takes priority_mutex_ — same lock order as
  // resumeExternalWithValue: never hold priority_mutex_ while taking
  // goroutines_mutex_).
  std::vector<Goroutine *> toWake;
  std::vector<uint32_t> delivered;
  size_t revived = 0;
  {
    std::lock_guard alock(abandoned_external_mutex_);
    if (abandoned_external_results_.empty()) return 0;
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g_uptr] : goroutines_) {
      Goroutine *g = g_uptr.get();
      if (!g || g->state != GoroutineState::Suspended) continue;
      std::lock_guard wm(g->wait_handle_mutex_);
      if (g->wait_handle.type != AwaitableType::EXTERNAL) continue;
      auto it = abandoned_external_results_.find(g->wait_handle.target_id);
      if (it == abandoned_external_results_.end()) continue;
      g->wait_handle.set_resume_value(std::move(it->second));
      delivered.push_back(it->first);
      toWake.push_back(g);
      revived++;
      ::havel::warn("[Scheduler] sweepAbandonedExternals: revived gid={} token={} "
                    "(async-host-call completion was delivered before its park "
                    "registered - result handed over on sweep)",
                    g->id, it->first);
    }
    for (uint32_t tok : delivered) {
      abandoned_external_results_.erase(tok);
    }
  }
  for (Goroutine *g : toWake) {
    unpark(g);
  }
  return revived;
}

bool Scheduler::removeHotkeyByAlias(const std::string &alias) {
  // Three-phase removal matching cleanupDoneGoroutines() lock ordering
  // (priority_mutex_ BEFORE goroutines_mutex_): collect the target under
  // goroutines_mutex_, purge its raw pointer from the run queues under
  // priority_mutex_, then erase the owning unique_ptr from the map. Purge
  // before erase is mandatory - otherwise hasRunnableFibers()/pickNext()
  // walk a dangling Goroutine* still sitting in a queue (UAF). See the
  // cleanupDoneGoroutines() doc comment.
  Goroutine *target = nullptr;
  {
    std::lock_guard glock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      if (g && g->persistent && g->hotkey_alias == alias) {
        // Mark as Done so it won't be picked up by the scheduler
        g->state = GoroutineState::Done;
        if (g->fiber) {
          g->fiber->state = FiberState::DONE;
        }
        target = g.get();
        break;
      }
    }
  }
  if (!target) {
    return false;
  }
  {
    std::lock_guard plock(priority_mutex_);
    removeFromQueues(target);
  }
  // Read the id before the erase: erase() destroys the unique_ptr and frees
  // the Goroutine, so touching target->id afterwards is a use-after-free.
  // ThreadSanitizer flags it on the debug log below.
  const uint32_t removed_id = target->id;
  {
    std::lock_guard glock(goroutines_mutex_);
    goroutines_.erase(removed_id);
  }
  ::havel::debug("[Scheduler] removeHotkeyByAlias: removed persistent goroutine gid={} alias='{}'",
                 removed_id, alias);
  return true;
}

bool Scheduler::hasRunnableFibers() const {
  std::lock_guard lock(priority_mutex_);
  size_t hk = hotkey_queue_.size(), rn = runnable_queue_.size(), bg = background_queue_.size();
  if (debugging::debug_io)
    ::havel::debug("[Scheduler] hasRunnableFibers: hotkey={} runnable={} bg={}", hk, rn, bg);
  for (auto *g : hotkey_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      return true;
  }
  for (auto *g : runnable_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      return true;
  }
  for (auto *g : background_queue_) {
    if (g && (g->state == GoroutineState::Runnable || g->state == GoroutineState::Created))
      return true;
  }
  return false;
}

size_t Scheduler::wakeSleepingGoroutines() {
  static const bool trace_cycle = std::getenv("HAVEL_TRACE_CYCLE");
  // Skip if called from inside conditional hotkey evaluation to prevent
  // re-entrant lock on goroutines_mutex_ (which is held by forEachConditionalHotkey
  // while collecting candidates, then released before calling the callback).
  // If the callback yields, processGoroutinesInline() may call us.
  if (g_in_conditional_hotkey_eval) {
    return 0;
  }

  auto now = std::chrono::steady_clock::now();
  size_t woken = 0;

  // Collect woken goroutines first under goroutines_mutex_,
  // then enqueue under priority_mutex_ separately to avoid
  // lock ordering violation (priority_mutex_ must not be
  // acquired while holding goroutines_mutex_).
  std::vector<Goroutine *> toWake;
  const bool trace_sleep = std::getenv("HAVEL_TRACE_SLEEP") != nullptr;
  {
    std::lock_guard lock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      assert(g != nullptr);
      // Skip goroutines that are already done
      auto state = g->state.load(std::memory_order_acquire);
      if (state == GoroutineState::Done)
        continue;
      if (state != GoroutineState::Suspended) {
        if (trace_sleep) {
          long due{0};
          {
            std::lock_guard wlock(g->wait_handle_mutex_);
            auto d = g->wait_handle.deadline;
            if (d != std::chrono::steady_clock::time_point{}) {
              due = std::chrono::duration_cast<std::chrono::milliseconds>(now - d).count();
            }
          }
          if (due > 0) {
            ::havel::warn("[LOST-WAKEUP] wake skip gid={} state-not-Suspended state={} but "
                          "deadline overdue {}ms",
                          id, (int)state, due);
          }
        }
        continue;
      }
      auto sr = g->suspension_reason.load(std::memory_order_acquire);
      if (sr != SuspensionReason::SleepWait) {
        if (trace_sleep) {
          long due{0};
          {
            std::lock_guard wlock(g->wait_handle_mutex_);
            auto d = g->wait_handle.deadline;
            if (d != std::chrono::steady_clock::time_point{}) {
              due = std::chrono::duration_cast<std::chrono::milliseconds>(now - d).count();
            }
          }
          if (due > 0) {
            ::havel::warn("[LOST-WAKEUP] wake skip gid={} reason-not-SleepWait reason={} but "
                          "deadline overdue {}ms",
                          id, (int)sr, due);
          }
        }
        continue;
      }
      {
        std::lock_guard wlock(g->wait_handle_mutex_);
        if (g->wait_handle.type != AwaitableType::SLEEP) {
          if (trace_sleep) {
            long due{0};
            auto d = g->wait_handle.deadline;
            if (d != std::chrono::steady_clock::time_point{}) {
              due = std::chrono::duration_cast<std::chrono::milliseconds>(now - d).count();
            }
            if (due > 0) {
              ::havel::warn(
                  "[LOST-WAKEUP] wake skip gid={} type-not-SLEEP type={} deadline overdue {}ms", id,
                  (int)g->wait_handle.type, due);
            } else {
              ::havel::info("[SLEEPDBG] wake skip gid={} type-not-SLEEP type={}", id,
                            (int)g->wait_handle.type);
            }
          }
          continue;
        }
        if (g->wait_handle.deadline == std::chrono::steady_clock::time_point{}) {
          if (trace_sleep) {
            ::havel::info("[SLEEPDBG] wake skip gid={} no-deadline", id);
          }
          continue;
        }
        // Add 1ms tolerance: when remaining is <1ms the sleep loop
        // in processGoroutines would sleep_for(0ms) (busy-wait), so
        // waking slightly early is better than spinning.
        if (now + std::chrono::milliseconds(1) < g->wait_handle.deadline) {
          if (trace_sleep) {
            long due =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - g->wait_handle.deadline)
                    .count();
            ::havel::info("[SLEEPDBG] wake skip gid={} not-yet-due dueMs={}", id, due);
          }
          continue;
        }
      }

      // Atomically transition from Suspended to Runnable only if not Done
      auto expected = GoroutineState::Suspended;
      if (!g->state.compare_exchange_strong(expected, GoroutineState::Runnable,
                                            std::memory_order_acq_rel, std::memory_order_acquire)) {
        // State changed (likely to Done), skip this goroutine
        if (trace_sleep) {
          ::havel::info("[SLEEPDBG] wake skip gid={} CAS-fail", id);
        }
        continue;
      }

      g->suspension_reason.store(SuspensionReason::None, std::memory_order_release);
      {
        std::lock_guard wlock(g->wait_handle_mutex_);
        g->wait_handle.clear();
      }
      toWake.push_back(g.get());
      woken++;
    }
  }

  if (!toWake.empty()) {
    std::lock_guard plock(priority_mutex_);
    for (auto *g : toWake) {
      if (std::getenv("HAVEL_TRACE_SLEEP")) {
        ::havel::info("[SLEEPDBG] wakeSleepingGoroutines promotes gid={} name='{}'", g->id,
                      g->name);
      }
      // Set resume value for sleep (returns null)
      g->wait_handle.resume_value = Value::makeNull();
      // Defense in depth: ensure goroutine isn't already in a queue
      removeFromQueues(g);
      if (g->priority == FiberPriority::HOTKEY) {
        hotkey_queue_.push_back(g);
      } else if (g->priority == FiberPriority::BACKGROUND) {
        background_queue_.push_back(g);
      } else {
        runnable_queue_.push_back(g);
      }
    }
  }

  if (trace_cycle) {
    auto next = nextSleepDeadline();
    long ms = -1;
    if (next) {
      ms = std::chrono::duration_cast<std::chrono::milliseconds>(*next -
                                                                 std::chrono::steady_clock::now())
               .count();
    }
    (void)woken;
    (void)ms;
  }
  return woken;
}

std::optional<std::chrono::steady_clock::time_point> Scheduler::nextSleepDeadline() const {
  std::optional<std::chrono::steady_clock::time_point> earliest;
  std::lock_guard lock(goroutines_mutex_);
  for (const auto &[id, g] : goroutines_) {
    if (g->state != GoroutineState::Suspended)
      continue;
    if (g->suspension_reason.load(std::memory_order_acquire) != SuspensionReason::SleepWait)
      continue;
    if (g->wait_handle.type != AwaitableType::SLEEP)
      continue;
    auto d = g->wait_handle.deadline;
    if (d == std::chrono::steady_clock::time_point{})
      continue;
    if (!earliest || d < *earliest) {
      earliest = d;
    }
  }
  return earliest;
}

void Scheduler::dumpGoroutineStates(const char *tag) const {
  std::lock_guard lock(goroutines_mutex_);
  ::havel::info("[Scheduler] [STALL={}] condEval={} goroutines={}", tag,
                (int)g_in_conditional_hotkey_eval, goroutines_.size());
  auto now = std::chrono::steady_clock::now();
  for (const auto &[id, g] : goroutines_) {
    if (!g)
      continue;
    auto st = g->state.load(std::memory_order_acquire);
    auto sr = g->suspension_reason.load(std::memory_order_acquire);
    std::string as;
    long deadlineOffsetMs = 0; // >0 = already past due (lost wakeup), <0 = still future
    {
      std::lock_guard wlock(g->wait_handle_mutex_);
      as = awaitableTypeString(g->wait_handle.type);
      auto d = g->wait_handle.deadline;
      if (d != std::chrono::steady_clock::time_point{}) {
        deadlineOffsetMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - d).count();
      }
    }
    ::havel::info("[Scheduler] [STALL={}] gid={} name='{}' state={} reason={} awaitableType={} "
                  "deadlineDueMs={}",
                  tag, id, g->name, (int)st, (int)sr, as, deadlineOffsetMs);
  }
}

void Scheduler::notifyWakeup() {
#ifndef _WIN32
  if (deferred_wakeup_fd_ >= 0) {
    uint64_t val = 1;
    ssize_t ret = write(deferred_wakeup_fd_, &val, sizeof(val));
    (void)ret;
  }
#endif
}

void Scheduler::schedule(DeferredAction fn, FiberPriority priority) {
  {
    std::lock_guard lock(deferred_mutex_);
    switch (priority) {
    case FiberPriority::HOTKEY:
      deferred_hotkey_.push_back(std::move(fn));
      break;
    case FiberPriority::BACKGROUND:
      deferred_background_.push_back(std::move(fn));
      break;
    default:
      deferred_normal_.push_back(std::move(fn));
      break;
    }
  }
  notifyWakeup();
}

void Scheduler::deferToVM(DeferredAction fn) {
  schedule(std::move(fn), FiberPriority::NORMAL);
}

size_t Scheduler::drainDeferredCallbacks(FiberPriority upTo) {
  if (vm_thread_id_ == std::thread::id()) {
    vm_thread_id_ = std::this_thread::get_id();
  }

#ifndef _WIN32
  if (deferred_wakeup_fd_ >= 0) {
    uint64_t val;
    while (read(deferred_wakeup_fd_, &val, sizeof(val)) == sizeof(val)) {
    }
  }
#endif

  size_t drained = 0;

  std::deque<DeferredAction> hotkey_acts;
  std::deque<DeferredAction> normal_acts;
  std::deque<DeferredAction> background_acts;
  {
    std::lock_guard lock(deferred_mutex_);
    if (static_cast<int>(upTo) >= static_cast<int>(FiberPriority::HOTKEY))
      hotkey_acts = std::move(deferred_hotkey_);
    if (static_cast<int>(upTo) >= static_cast<int>(FiberPriority::NORMAL))
      normal_acts = std::move(deferred_normal_);
    if (static_cast<int>(upTo) >= static_cast<int>(FiberPriority::BACKGROUND))
      background_acts = std::move(deferred_background_);
  }

  auto drainOneQueue = [&](std::deque<DeferredAction> &acts) {
    for (auto &fn : acts) {
      try {
        fn();
      } catch (const std::exception &e) {
        ::havel::warn("Scheduler: deferred action threw: {}", e.what());
      }
      // Count every callback that was dequeued and attempted, regardless of
      // whether it threw. Callers (e.g. ExecutionEngine's event loop) use this
      // count to detect "any work happened"; counting only successes would
      // hide runaway exceptions as "idle" and starve the scheduler.
      ++drained;
    }
  };

  drainOneQueue(hotkey_acts);
  drainOneQueue(normal_acts);
  drainOneQueue(background_acts);

  return drained;
}

size_t Scheduler::cleanupDoneGoroutines() {
  // Three-phase cleanup, each phase holding a single lock in declared order
  // (priority_mutex_ BEFORE goroutines_mutex_) to avoid lock-order inversion.
  // Phase 1: collect Done goroutines under goroutines_mutex_ only.
  // Phase 2: remove from queues under priority_mutex_ only.
  // Phase 3: erase from map under goroutines_mutex_ only.
  //
  // Two-phase commit discipline: phase 3 erases ONLY the entries phase 1
  // validated. It must not re-scan for "anything Done" - a goroutine that
  // transitioned to Done between the phases has an owner thread that may
  // still be between its own markGoroutineDone() and its last raw-pointer
  // use, and erasing the owning unique_ptr there would free it under that
  // thread. Late-Done goroutines are simply collected by the next pass.
  auto t_start = std::chrono::steady_clock::now();
  auto t_start_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(t_start.time_since_epoch()).count();
  std::thread::id caller = std::this_thread::get_id();

  // Phase 1: collect Done goroutines under goroutines_mutex_ only.
  // Goroutine ids are never reused (next_goroutine_id_ is a monotonic
  // atomic), so id-keyed erasure cannot hit a recycled entry.
  std::vector<uint32_t> done_ids;
  {
    std::lock_guard glock(goroutines_mutex_);
    for (auto &[id, g] : goroutines_) {
      if (g && g->state == GoroutineState::Done) {
        done_ids.push_back(id);
      }
    }
  }

  // Phase 2: remove from queues under priority_mutex_ only. The id-to-
  // pointer re-lookup revalidates under the map lock so a goroutine that
  // left the map (or left Done) since phase 1 is skipped, never purged as
  // a dangling pointer.
  {
    std::lock_guard plock(priority_mutex_);
    for (uint32_t id : done_ids) {
      Goroutine *g = nullptr;
      {
        std::lock_guard glock(goroutines_mutex_);
        auto it = goroutines_.find(id);
        if (it != goroutines_.end() && it->second && it->second->state == GoroutineState::Done) {
          g = it->second.get();
        }
      }
      if (g) {
        removeFromQueues(g);
      }
    }
  }

  // Phase 3: erase from map under goroutines_mutex_ only - by phase-1 id.
  size_t removed = 0;
  {
    std::lock_guard glock(goroutines_mutex_);
    for (uint32_t id : done_ids) {
      auto it = goroutines_.find(id);
      if (it != goroutines_.end() && it->second && it->second->state == GoroutineState::Done) {
        goroutines_.erase(it);
        ++removed;
      }
    }
  }

  // Diagnostic logging gated by HAVEL_TRACE_CLEANUP. Bypasses the spdlog
  // debug-level filter so traces are visible even at INFO log level.
  if (std::getenv("HAVEL_TRACE_CLEANUP")) {
    auto t_end = std::chrono::steady_clock::now();
    auto dur_us = std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count();
    (void)removed;
    (void)dur_us;
    (void)caller;
    (void)t_start_ns;
  }
  return removed;
}

void Scheduler::removeFromQueues(Goroutine *g) {
  // Caller must hold priority_mutex_.
  if (!g)
    return;
  assert(priority_mutex_owned() && "removeFromQueues requires priority_mutex_");
  auto purge = [&](std::deque<Goroutine *> &q) {
    q.erase(std::remove(q.begin(), q.end(), g), q.end());
  };
  purge(hotkey_queue_);
  purge(runnable_queue_);
  purge(background_queue_);
}

bool Scheduler::priority_mutex_owned() const {
#if defined(NDEBUG)
  return true; // lockdep is a debug-build facility
#else
  // Poor-man's lockdep - the std equivalent of lockdep_assert_held().
  // try_lock() on a mutex this thread already holds fails (glibc
  // PTHREAD_MUTEX_NORMAL answers EBUSY), so a SUCCESSFUL try_lock proves
  // the caller did NOT hold the mutex: exactly the contract violation the
  // caller's assert reports. We release immediately and return false.
  // Caveat: the C++ standard calls same-thread relock of a non-recursive
  // mutex undefined; on glibc/Linux try_lock answers EBUSY and the
  // unlock balances our own successful try_lock. Debug builds only.
  if (priority_mutex_.try_lock()) {
    priority_mutex_.unlock();
    return false;
  }
  return true;
#endif
}

void Scheduler::markGoroutineDone(Goroutine *g) {
  if (!g)
    return;
  // Set state first so any concurrent pickNext() popRunnable sees Done and
  // rotates past us; the subsequent removeFromQueues then reclaims the slot.
  g->state.store(GoroutineState::Done, std::memory_order_release);
  std::lock_guard lock(priority_mutex_);
  removeFromQueues(g);
}

std::vector<uint64_t> Scheduler::collectUpdateCallbackIds() {
  std::lock_guard lock(goroutines_mutex_);
  std::vector<uint64_t> ids;
  for (auto &[id, g] : goroutines_) {
    if (g && g->update_callback_id != 0) {
      ids.push_back(g->update_callback_id);
      g->update_callback_id = 0;
    }
  }
  return ids;
}

Scheduler::Goroutine *Scheduler::getHotkeyByAlias(const std::string &alias) {
  std::lock_guard lock(goroutines_mutex_);
  for (auto &[id, g] : goroutines_) {
    if (g && g->persistent && g->hotkey_alias == alias) {
      return g.get();
    }
  }
  return nullptr;
}

void Scheduler::setHotkeyPolicy(Goroutine *g, HotkeyPolicy policy) {
  if (!g)
    return;
  g->hotkey_policy = policy;
}

HotkeyPolicy Scheduler::getHotkeyPolicy(Goroutine *g) const {
  if (!g)
    return HotkeyPolicy::Drop;
  return g->hotkey_policy;
}

size_t Scheduler::hotkeyCount() const {
  std::lock_guard lock(goroutines_mutex_);
  size_t count = 0;
  for (const auto &[id, g] : goroutines_) {
    if (g && g->persistent)
      count++;
  }
  return count;
}

size_t Scheduler::activeHotkeyCount() const {
  std::lock_guard lock(goroutines_mutex_);
  size_t count = 0;
  for (const auto &[id, g] : goroutines_) {
    if (g && g->persistent &&
        (g->state == GoroutineState::Running || g->state == GoroutineState::Runnable ||
         g->state == GoroutineState::Created)) {
      count++;
    }
  }
  return count;
}

size_t Scheduler::suspendedHotkeyCount() const {
  std::lock_guard lock(goroutines_mutex_);
  size_t count = 0;
  for (const auto &[id, g] : goroutines_) {
    if (g && g->persistent && g->state == GoroutineState::Suspended) {
      count++;
    }
  }
  return count;
}

std::vector<std::string> Scheduler::getHotkeyAliases() const {
  std::lock_guard lock(goroutines_mutex_);
  std::vector<std::string> result;
  for (const auto &[id, g] : goroutines_) {
    if (g && g->persistent && !g->hotkey_alias.empty()) {
      result.push_back(g->hotkey_alias);
    }
  }
  return result;
}

std::vector<Scheduler::GoroutineInfo> Scheduler::getGoroutineList() const {
  std::lock_guard lock(goroutines_mutex_);
  std::vector<GoroutineInfo> result;
  result.reserve(goroutines_.size());
  for (const auto &[id, g] : goroutines_) {
    if (!g)
      continue;
    GoroutineInfo info;
    info.id = g->id;
    info.name = g->name;
    info.state = goroutineStateString(g->state.load());
    info.suspension_reason = suspensionReasonString(g->suspension_reason.load());
    info.priority = fiberPriorityString(g->priority);
    {
      info.wait_type = awaitableTypeString(g->wait_handle.type);
      info.wait_target_id = g->wait_handle.target_id;
    }
    info.persistent = g->persistent;
    info.hotkey_alias = g->hotkey_alias;
    info.hotkey_policy = hotkeyPolicyString(g->hotkey_policy);
    info.parent_id = g->parent_id;
    info.instructions_executed = g->instructions_executed;
    info.ip = g->ip;
    info.has_fiber = (g->fiber != nullptr);
    if (g->fiber) {
      info.fiber_id = g->fiber->id;
      info.fiber_state = g->fiber->stateString();
      info.fiber_suspension_reason = g->fiber->suspensionReasonString();
      info.fiber_call_stack_depth = g->fiber->call_stack.size();
      info.fiber_stack_size = g->fiber->stack.size();
      info.fiber_had_error = g->fiber->had_error;
      info.fiber_error_message = g->fiber->error_message;
    }
    result.push_back(std::move(info));
  }
  return result;
}

Scheduler::SchedulerSummary Scheduler::getSchedulerSummary() const {
  SchedulerSummary s;
  s.running = running_.load();
  s.goroutine_count = goroutineCount();
  s.runnable_count = runnableCount();
  s.suspended_count = suspendedCount();
  s.hotkey_count = hotkeyCount();
  s.active_hotkey_count = activeHotkeyCount();
  s.suspended_hotkey_count = suspendedHotkeyCount();
  s.default_tick_instructions = default_tick_instructions_;
  s.hotkey_tick_instructions = hotkey_tick_instructions_;
  {
    auto *cur = current_.load();
    s.current_goroutine_id = cur ? cur->id : 0;
  }
  {
    std::lock_guard lock(goroutines_mutex_);
    for (const auto &[id, g] : goroutines_) {
      if (!g)
        continue;
      auto st = g->state.load();
      if (st == GoroutineState::Done)
        s.done_count++;
      else if (st == GoroutineState::Created)
        s.created_count++;
      else if (st == GoroutineState::Running)
        s.running_count++;
    }
  }
  {
    std::lock_guard lock(priority_mutex_);
    s.hotkey_queue_size = hotkey_queue_.size();
    s.normal_queue_size = runnable_queue_.size();
    s.background_queue_size = background_queue_.size();
  }
  {
    s.deferred_hotkey_count = deferred_hotkey_.size();
    s.deferred_normal_count = deferred_normal_.size();
    s.deferred_background_count = deferred_background_.size();
  }
  return s;
}

Scheduler::GoroutineInfo Scheduler::getGoroutineInfoById(uint32_t id) const {
  std::lock_guard lock(goroutines_mutex_);
  auto it = goroutines_.find(id);
  if (it == goroutines_.end() || !it->second) {
    return GoroutineInfo{};
  }
  auto *g = it->second.get();
  GoroutineInfo info;
  info.id = g->id;
  info.name = g->name;
  info.state = goroutineStateString(g->state.load());
  info.suspension_reason = suspensionReasonString(g->suspension_reason.load());
  info.priority = fiberPriorityString(g->priority);
  {
    info.wait_type = awaitableTypeString(g->wait_handle.type);
    info.wait_target_id = g->wait_handle.target_id;
  }
  info.persistent = g->persistent;
  info.hotkey_alias = g->hotkey_alias;
  info.hotkey_policy = hotkeyPolicyString(g->hotkey_policy);
  info.parent_id = g->parent_id;
  info.instructions_executed = g->instructions_executed;
  info.ip = g->ip;
  info.has_fiber = (g->fiber != nullptr);
  if (g->fiber) {
    info.fiber_id = g->fiber->id;
    info.fiber_state = g->fiber->stateString();
    info.fiber_suspension_reason = g->fiber->suspensionReasonString();
    info.fiber_call_stack_depth = g->fiber->call_stack.size();
    info.fiber_stack_size = g->fiber->stack.size();
    info.fiber_had_error = g->fiber->had_error;
    info.fiber_error_message = g->fiber->error_message;
  }
  return info;
}

} // namespace havel::compiler