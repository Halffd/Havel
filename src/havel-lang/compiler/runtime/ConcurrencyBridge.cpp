#include "ConcurrencyBridge.hpp"
#include "../../../utils/Logger.hpp"
#include "../vm/VM.hpp"
#include "../../runtime/concurrency/Fiber.hpp"
#include "../../runtime/concurrency/Scheduler.hpp"
#include "../../runtime/concurrency/Thread.hpp"
#include "EventQueue.hpp"
#include <atomic>
#include <chrono>

namespace havel::compiler {

ConcurrencyBridge::ConcurrencyBridge(const ::havel::HostContext &ctx) : ctx_(&ctx), vm_(ctx.vm) {
  event_queue_ = std::make_unique<EventQueue>();
  // The sweep collects intervals the script dropped without calling stop().
  // Drop this bridge's pin for it too, or a toggle-style script (create
  // timers, null the globals) leaks one external root per timer forever and
  // every GC cycle marks all of them.
  if (vm_) {
    vm_->getHeap().addIntervalFreedHook([this](uint32_t id) {
      auto it = interval_callbacks_.find(id);
      if (it != interval_callbacks_.end()) {
        vm_->releaseCallback(it->second);
        interval_callbacks_.erase(it);
      }
    });
  }
}

ConcurrencyBridge::~ConcurrencyBridge() {

  // Clean up active threads
  {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    for (auto &[id, thread] : active_threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
  }

}

void ConcurrencyBridge::install(PipelineOptions &options) {
  // Thread operations (snake_case + dot aliases)
  options.host_functions["thread_spawn"] = [this](const std::vector<Value> &args) {
    return threadSpawn(args);
  };
  options.host_functions["thread.spawn"] = options.host_functions["thread_spawn"];

  options.host_functions["thread_join"] = [this](const std::vector<Value> &args) {
    return threadJoin(args);
  };
  options.host_functions["thread.join"] = options.host_functions["thread_join"];

  options.host_functions["thread_send"] = [this](const std::vector<Value> &args) {
    return threadSend(args);
  };
  options.host_functions["thread.send"] = options.host_functions["thread_send"];

  options.host_functions["thread_receive"] = [this](const std::vector<Value> &args) {
    return threadReceive(args);
  };
  options.host_functions["thread.receive"] = options.host_functions["thread_receive"];

  // Spec's async module (docs/specs/Havel.md Async section): string-keyed
  // channels. send pushes, receive blocks until a message arrives,
  // tryReceive returns "" when empty. State persists for the host process.
  options.host_functions["async_send"] = [this](const std::vector<Value> &args) {
    return asyncSend(args);
  };
  options.host_functions["async.send"] = options.host_functions["async_send"];
  options.host_functions["async_receive"] = [this](const std::vector<Value> &args) {
    return asyncReceive(args);
  };
  options.host_functions["async.receive"] = options.host_functions["async_receive"];
  options.host_functions["async_tryReceive"] = [this](const std::vector<Value> &args) {
    return asyncTryReceive(args);
  };
  options.host_functions["async.tryReceive"] = options.host_functions["async_tryReceive"];

  // Interval operations (snake_case + dot aliases)
  options.host_functions["interval_start"] = [this](const std::vector<Value> &args) {
    return intervalStart(args);
  };
  options.host_functions["interval.start"] = options.host_functions["interval_start"];

options.host_functions["interval_stop"] = [this](const std::vector<Value> &args) {
return intervalStop(args);
};
options.host_functions["interval.stop"] = options.host_functions["interval_stop"];

options.host_functions["interval_pause"] = [this](const std::vector<Value> &args) {
return intervalPause(args);
};
options.host_functions["interval.pause"] = options.host_functions["interval_pause"];

options.host_functions["interval_resume"] = [this](const std::vector<Value> &args) {
return intervalResume(args);
};
options.host_functions["interval.resume"] = options.host_functions["interval_resume"];

// Timeout operations (snake_case + dot aliases)
  // Timeout functions are provided by VMHostFunctions (timeout, timeout.start, timeout.cancel)
  // with proper GC pinning. ConcurrencyBridge does not register duplicates.

  // Channel operations (snake_case + dot aliases)
  options.host_functions["channel_new"] = [this](const std::vector<Value> &args) {
    return channelNew(args);
  };
  options.host_functions["channel.new"] = options.host_functions["channel_new"];

  options.host_functions["channel_send"] = [this](const std::vector<Value> &args) {
    return channelSend(args);
  };
  options.host_functions["channel.send"] = options.host_functions["channel_send"];

  options.host_functions["channel_receive"] = [this](const std::vector<Value> &args) {
    return channelReceive(args);
  };
  options.host_functions["channel.receive"] = options.host_functions["channel_receive"];

  options.host_functions["channel_close"] = [this](const std::vector<Value> &args) {
    return channelClose(args);
  };
  options.host_functions["channel.close"] = options.host_functions["channel_close"];

  // Non-blocking state query for channel iterators (see ITER_NEXT in
  // VMCollections.cpp): a resume on a closed+drained channel must yield
  // iteration-done, not a null data value.
  options.host_functions["channel_state"] =
      [this](const std::vector<Value> &args) -> Value {
        if (args.empty() || !args[0].isChannelId()) {
          return Value::makeInt(-1); // not a channel
        }
        std::lock_guard<std::mutex> lock(channels_mutex_);
        auto it = channels_.find(args[0].asChannelId());
        if (it == channels_.end()) {
          // Closed channels are erased from the map when drained: absent ==
          // closed and empty.
          return Value::makeInt(2);
        }
        if (it->second->closed && it->second->queue.empty()) {
          return Value::makeInt(2); // closed and drained
        }
        if (it->second->closed) {
          return Value::makeInt(1); // closed, buffered items remain
        }
        return Value::makeInt(0); // open
      };
}

Value ConcurrencyBridge::threadSpawn(const std::vector<Value> &args) {
  if (args.empty() || (!args[0].isClosureId() && !args[0].isFunctionObjId())) {
    return Value::makeNull();
  }

  ::havel::info("[CONCURRENCY] threadSpawn called, vm_={}, scheduler_={}", (void*)vm_, vm_ ? (void*)vm_->scheduler_ : nullptr);
  
  // If scheduler is available, spawn as a goroutine
  if (vm_ && vm_->scheduler_) {
    ::havel::info("[CONCURRENCY] spawning goroutine via scheduler");
    uint32_t gid = vm_->spawnGoroutine(args[0], {});
    ::havel::info("[CONCURRENCY] goroutine spawned with id={}", gid);
    return Value::makeThreadId(gid);
  }

  // No scheduler: execute synchronously via vm_->call
  // This runs the closure inline and returns immediately.
  // The returned thread will be in "completed" state for threadJoin.
  ::havel::info("[CONCURRENCY] no scheduler, calling synchronously");
  uint32_t thread_id;
  {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    thread_id = next_thread_id_++;
    sync_threads_.insert(thread_id);
  }

  Value result = vm_->call(args[0], {});
  (void)result;

  return Value::makeThreadId(thread_id);
}

Value ConcurrencyBridge::threadJoin(const std::vector<Value> &args) {
  if (args.empty() || !args[0].isThreadId()) {
    return Value::makeNull();
  }

  uint32_t thread_id = args[0].asThreadId();

  
  // Check if this was a synchronous thread (no scheduler)
  {
    std::lock_guard<std::mutex> lock(threads_mutex_);
    if (sync_threads_.count(thread_id)) {
      sync_threads_.erase(thread_id);
      return Value::makeNull();
    }
  }

  // Check scheduler for goroutine state
  if (vm_ && vm_->scheduler_) {
    auto *sched = vm_->scheduler_;
    auto *g = sched->get(thread_id);
    if (!g) {
      return Value::makeNull();
    }

    // Already finished: hand back the published result.
    if (g->state == Scheduler::GoroutineState::Done) {
      Value result;
      if (sched->readCompletion(g, result)) {
        return result;
      }
      return Value::makeNull();
    }

    // If we're inside a goroutine (ExecutionEngine mode), request fiber suspension
    // The ExecutionEngine will unpark when goroutine completes
    if (sched->current() != nullptr) {
      vm_->requestSuspension(
          static_cast<uint8_t>(SuspensionReason::THREAD_JOIN),
          reinterpret_cast<void *>(static_cast<uintptr_t>(thread_id)));
    } else {
      // Main script (headless or full mode): execute goroutine synchronously
      // This drives the goroutine to completion via vm_->call()
      if (g->state == Scheduler::GoroutineState::Created) {
        Value result = vm_->call(g->callable, g->locals);
        // Route the Done transition through markGoroutineDone(): the raw
        // `g->state = Done` write it replaces left the goroutine's pointer
        // sitting in its run queue as a zombie (queue poisoning - pickNext
        // logs [POP-DONE] and skips, but the slot is wasted until cleanup).
        // markGoroutineDone stores with release ordering AND purges the
        // queues under priority_mutex_, matching the yield()/yieldCurrent-
        // AndCheckTimers() discipline.
        if (g->fiber) {
          g->fiber->state = FiberState::DONE;
        }
        sched->markGoroutineDone(g);
        // Publish so a later join of the same target sees the same value.
        sched->publishCompletion(g, result);
        return result;
      }
    }
  }

  return Value::makeNull();
}

Value ConcurrencyBridge::threadSend(const std::vector<Value> &args) {
  if (args.size() < 2 || !args[0].isThreadId()) {
    return Value::makeNull();
  }

  uint32_t thread_id = args[0].asThreadId();
  Value message = args[1];

  std::lock_guard<std::mutex> lock(threads_mutex_);
  thread_mailboxes_[thread_id].push_back(message);

  return Value::makeNull();
}

Value ConcurrencyBridge::threadReceive(const std::vector<Value> &args) {
  if (args.empty() || !args[0].isThreadId()) {
    return Value::makeNull();
  }

  uint32_t thread_id = args[0].asThreadId();

  std::lock_guard<std::mutex> lock(threads_mutex_);
  auto &mailbox = thread_mailboxes_[thread_id];
  
  if (mailbox.empty()) {
    return Value::makeNull();
  }

  Value message = mailbox.front();
  mailbox.erase(mailbox.begin());
  
  return message;
}

// --- Spec's async module (docs/specs/Havel.md Async section) ---------------
// String-keyed channels shared across the host process. The registry is
// function-static so it persists across script reloads. Values are stored
// as-is (like thread mailboxes); a condition variable wakes blocking
// receivers when a sender pushes.

namespace {
std::mutex &asyncChannelsMutex() {
  static std::mutex m;
  return m;
}
std::unordered_map<std::string,
                   std::pair<std::deque<Value>, std::condition_variable>>
    &asyncChannels() {
  static std::unordered_map<
      std::string, std::pair<std::deque<Value>, std::condition_variable>>
      channels;
  return channels;
}
} // namespace

Value ConcurrencyBridge::asyncSend(const std::vector<Value> &args) {
  if (args.size() < 2) {
    return Value::makeNull();
  }
  auto *vm = ctx_ ? ctx_->vm : nullptr;
  if (!vm) {
    return Value::makeNull();
  }
  if (!args[0].isStringValId() && !args[0].isStringId()) {
    return Value::makeNull();
  }
  if (!args[1].isStringValId() && !args[1].isStringId()) {
    return Value::makeNull();
  }
  std::string chan = vm->resolveStringKey(args[0]);
  std::string data = vm->resolveStringKey(args[1]);
  auto ref = vm->getHeap().allocateString(std::move(data));
  Value stored = Value::makeStringId(ref.id);
  {
    std::lock_guard<std::mutex> lock(asyncChannelsMutex());
    auto &entry = asyncChannels()[chan];
    entry.first.push_back(std::move(stored));
    entry.second.notify_all();
  }
  return Value::makeNull();
}

Value ConcurrencyBridge::asyncReceive(const std::vector<Value> &args) {
  if (args.empty()) {
    return Value::makeNull();
  }
  std::string chan;
  {
    auto *vm = ctx_ ? ctx_->vm : nullptr;
    if (!vm) {
      return Value::makeNull();
    }
    if (args[0].isStringValId() || args[0].isStringId()) {
      chan = vm->resolveStringKey(args[0]);
    } else {
      return Value::makeNull();
    }
  }
  std::unique_lock<std::mutex> lock(asyncChannelsMutex());
  auto &entry = asyncChannels()[chan];
  entry.second.wait(lock, [&entry] { return !entry.first.empty(); });
  Value message = entry.first.front();
  entry.first.pop_front();
  return message;
}

Value ConcurrencyBridge::asyncTryReceive(const std::vector<Value> &args) {
  if (args.empty()) {
    return Value::makeNull();
  }
  std::string chan;
  {
    auto *vm = ctx_ ? ctx_->vm : nullptr;
    if (!vm) {
      return Value::makeNull();
    }
    if (args[0].isStringValId() || args[0].isStringId()) {
      chan = vm->resolveStringKey(args[0]);
    } else {
      return Value::makeNull();
    }
  }
  std::lock_guard<std::mutex> lock(asyncChannelsMutex());
  auto &entry = asyncChannels()[chan];
  if (entry.first.empty()) {
    auto *vm = ctx_ ? ctx_->vm : nullptr;
    if (vm) {
      auto ref = vm->getHeap().allocateString("");
      return Value::makeStringId(ref.id);
    }
    return Value::makeNull();
  }
  Value message = entry.first.front();
  entry.first.pop_front();
  return message;
}

Value ConcurrencyBridge::intervalStart(const std::vector<Value> &args) {  if (args.size() < 2 || (!args[1].isClosureId() && !args[1].isFunctionObjId())) {
    return Value::makeNull();
  }

  if (!vm_) return Value::makeNull();

  int64_t interval_ms = 0;
auto parsed = vm_->parseDuration(args[0]);
if (!parsed) return Value::makeNull();
interval_ms = *parsed;

Value callback = args[1];
// Close the closure's open upvalues NOW: the interval fires LATER, after
// the creating method has returned and its locals region has been recycled
// (the same bug registerCallback closes for - VMCb.cpp). Open cells would
// read recycled locals as garbage: @field writes in class-method interval
// bodies threw "OBJECT_SET expects object container" nondeterministically,
// depending on what reused the frame's slots before the first fire.
if (callback.isClosureId()) {
  vm_->closeOpenUpvaluesForSpawn(callback.asClosureId());
}
auto intervalIdPtr = std::make_shared<uint32_t>(0);
// Tracks whether a fire for this interval is queued but not yet
// dispatched. The timer thread skips queuing a new fire while the flag
// is set, so a body slower than the period cannot accumulate a backlog.
auto inFlight = std::make_shared<std::atomic<bool>>(false);

  auto vm_cb = [vm = vm_, callback, intervalIdPtr, inFlight]() {
    // A fire is already queued (or still running): do not queue another
    // one. The interval fires again only after the previous body
    // completed - otherwise a body slower than the period piles up
    // events, and every queued body consumes the VM's instruction budget
    // again (observed: a 5ms interval with a 15s body queued thousands
    // of fires and burned the whole budget on repeated failures).
    bool expected = false;
    if (!inFlight->compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel)) {
      return;
    }
    auto *eq = vm->getEventQueue();
    if (eq && !eq->isShutdown()) {
      auto *payload = new TimerFirePayload(
          TimerFirePayload::fromClosure(callback, *intervalIdPtr));
      payload->in_flight = inFlight;
      eq->push(Event(EventType::TIMER_FIRE, 0, payload));
    } else {
      // The queue is gone: clear the flag so a later attempt is not
      // blocked by a fire that will never be dispatched.
      inFlight->store(false, std::memory_order_release);
    }
  };

auto intervalObj = std::make_shared<Interval>(static_cast<int>(interval_ms), std::move(vm_cb));
auto intervalRef = vm_->getHeap().allocateIntervalObj(intervalObj);
*intervalIdPtr = intervalRef.id;
// Pin the closure: the heap Interval object holds no Value the GC can trace
// (the callback is a C++ std::function), so an unpinned closure is collected
// the moment the script drops the handle while the timer keeps ticking.
interval_callbacks_[intervalRef.id] =
static_cast<uint32_t>(vm_->registerCallback(callback));
return Value::makeIntervalId(intervalRef.id);
}

Value ConcurrencyBridge::intervalStop(const std::vector<Value> &args) {
if (args.empty() || !args[0].isIntervalId()) {
return Value::makeNull();
}

if (!vm_) return Value::makeNull();

uint32_t interval_id = args[0].asIntervalId();
auto *intervalObj = vm_->getHeap().interval(interval_id);
if (intervalObj) {
intervalObj->stop();
}

auto cb = interval_callbacks_.find(interval_id);
if (cb != interval_callbacks_.end()) {
vm_->releaseCallback(cb->second);
interval_callbacks_.erase(cb);
}

return Value::makeNull();
}

Value ConcurrencyBridge::intervalPause(const std::vector<Value> &args) {
if (args.empty() || !args[0].isIntervalId()) {
return Value::makeNull();
}

if (!vm_) return Value::makeNull();

uint32_t interval_id = args[0].asIntervalId();
auto *intervalObj = vm_->getHeap().interval(interval_id);
if (intervalObj) {
intervalObj->pause();
}

return Value::makeNull();
}

Value ConcurrencyBridge::intervalResume(const std::vector<Value> &args) {
if (args.empty() || !args[0].isIntervalId()) {
return Value::makeNull();
}

if (!vm_) return Value::makeNull();

uint32_t interval_id = args[0].asIntervalId();
auto *intervalObj = vm_->getHeap().interval(interval_id);
if (intervalObj) {
intervalObj->resume();
}

return Value::makeNull();
}

Value ConcurrencyBridge::channelNew(const std::vector<Value> &args) {
  (void)args; // No arguments needed

  uint32_t channel_id;
  {
    std::lock_guard<std::mutex> lock(channels_mutex_);
    channel_id = next_channel_id_++;
    channels_[channel_id] = std::make_unique<Channel>();
  }

  return Value::makeChannelId(channel_id);
}

Value ConcurrencyBridge::channelSend(const std::vector<Value> &args) {
    if (args.size() < 2 || !args[0].isChannelId()) {
        return Value::makeNull();
    }

    uint32_t channel_id = args[0].asChannelId();
    Value value = args[1];

    std::lock_guard<std::mutex> lock(channels_mutex_);
    auto it = channels_.find(channel_id);
    if (it == channels_.end() || it->second->closed) {
        return Value::makeBool(false);
    }

    it->second->queue.push(value);
    it->second->cv.notify_one();

    // Deliver the value directly to a suspended waiter (goroutine or main
    // fiber) and unpark it. The waiter's resume replaces the null
    // placeholder on its stack with this value. Without this the waiter is
    // never resumed: channel_wait_map_ is never populated and no
    // CHANNEL_RECV event handler is registered anywhere.
    if (vm_ && vm_->scheduler_) {
      auto *waiter = vm_->scheduler_->findGoroutineByWaitTarget(
          Scheduler::AwaitableType::CHANNEL_RECV, channel_id);
      if (waiter) {
        Value delivered = it->second->queue.front();
        it->second->queue.pop();
        waiter->wait_handle.resume_value = delivered;
        vm_->scheduler_->unpark(waiter);
      }
    }

    // Resume any suspended VM fiber waiting on this channel
    if (vm_) {
        vm_->resumeChannelWait(channel_id);
    }

    return Value::makeBool(true);
}

Value ConcurrencyBridge::channelReceive(const std::vector<Value> &args) {
    ::havel::info("[CONCURRENCY] channelReceive called, args.size={}", args.size());
    if (args.empty() || !args[0].isChannelId()) {
        return Value::makeNull();
    }

    uint32_t channel_id = args[0].asChannelId();

    std::unique_lock<std::mutex> lock(channels_mutex_);
    auto it = channels_.find(channel_id);
    if (it == channels_.end()) {
        return Value::makeNull();
    }

    // If data is available, return it immediately
    if (!it->second->queue.empty()) {
        Value value = it->second->queue.front();
        it->second->queue.pop();
        return value;
    }

    // Channel closed and empty
    if (it->second->closed) {
        return Value::makeNull();
    }

    // No data available - check if we're in a goroutine context
    // If so, suspend instead of blocking
    auto* vm = getVM();
    auto* sched = vm ? vm->getScheduler() : nullptr;
    if (sched) {
        auto* current_g = sched->current();
        ::havel::info("[CONCURRENCY] channelReceive: sched={}, current_g={}, state={}", 
            (void*)sched, current_g ? (void*)current_g : nullptr, current_g ? (int)current_g->state.load() : -1);
        // Any goroutine context (Running or Runnable - a host call runs with
        // the goroutine marked Runnable in the launcher flow): suspend SELF
        // and register the channel wait on the current goroutine. The sender
        // unparks it via findGoroutineByWaitTarget(CHANNEL_RECV). The old
        // code only handled state==Running and otherwise parked the wait on
        // sched->get(1), which does not exist when the user script is
        // itself a spawned goroutine (launcher's __main__), so the waiter
        // could never be resumed.
        if (current_g) {
            current_g->wait_handle.set_channel_recv(channel_id);
            vm->requestSuspension(
                static_cast<uint8_t>(SuspensionReason::CHANNEL_RECV),
                reinterpret_cast<void*>(static_cast<intptr_t>(channel_id)));
            ::havel::info("[CONCURRENCY] channelReceive: requested suspension for channel_id={}", channel_id);
            return Value::makeNull(); // placeholder, replaced on resume
        }
        // Main fiber or non-running goroutine: also set wait_handle on main goroutine
        else {
            ::havel::info("[CONCURRENCY] channelReceive: main fiber suspending for channel_id={}", channel_id);
            // Find main goroutine (id=1) and set its wait_handle
            auto* main_g = sched->get(1);
            if (main_g) {
                main_g->wait_handle.set_channel_recv(channel_id);
                ::havel::info("[CONCURRENCY] channelReceive: set wait_handle on main goroutine for channel_id={}", channel_id);
            }
            vm->requestSuspension(
                static_cast<uint8_t>(SuspensionReason::CHANNEL_RECV),
                reinterpret_cast<void*>(static_cast<intptr_t>(channel_id)));
            ::havel::info("[CONCURRENCY] channelReceive: requested main fiber suspension for channel_id={}", channel_id);
            return Value::makeNull(); // placeholder, replaced on resume
        }
    }

    // Main thread (not in a goroutine) - poll instead of blocking
    // so goroutines can run and send on this channel.
    // Release mutex before processing events to avoid deadlock when
    // a goroutine calls channelSend (which also locks channels_mutex_).
    while (it->second->queue.empty() && !it->second->closed) {
        lock.unlock();
        if (vm) {
            vm->processEventsAndYield();
        }
        lock.lock();
        it->second->cv.wait_for(lock, std::chrono::milliseconds(10), [&] {
            return !it->second->queue.empty() || it->second->closed;
        });
    }

    if (it->second->queue.empty() && it->second->closed) {
        return Value::makeNull();
    }

    Value value = it->second->queue.front();
    it->second->queue.pop();

    return value;
}

Value ConcurrencyBridge::channelClose(const std::vector<Value> &args) {
  if (args.empty() || !args[0].isChannelId()) {
    return Value::makeNull();
  }

  uint32_t channel_id = args[0].asChannelId();

  std::lock_guard<std::mutex> lock(channels_mutex_);
  auto it = channels_.find(channel_id);
  if (it != channels_.end()) {
    it->second->closed = true;
    it->second->cv.notify_all();
    // Close must unpark suspended receivers: a goroutine (or the main
    // fiber) parked in CHANNEL_RECV on an empty channel would otherwise
    // sleep forever - `for v in ch` / receive() after close must wake,
    // see null, and treat the channel as drained. channelReceive returns
    // null for closed+empty, which both call sites translate to
    // iteration-done / immediate null.
    if (vm_ && vm_->scheduler_) {
      std::vector<Scheduler::Goroutine *> waiters;
      vm_->scheduler_->forEachGoroutine([&](Scheduler::Goroutine *g) {
        if (!g || g->state.load(std::memory_order_acquire) !=
                      Scheduler::GoroutineState::Suspended)
          return;
        std::lock_guard wlock(g->wait_handle_mutex_);
        if (g->wait_handle.type == Scheduler::AwaitableType::CHANNEL_RECV &&
            g->wait_handle.target_id == channel_id) {
          waiters.push_back(g);
        }
      });
      for (auto *g : waiters) {
        std::lock_guard wlock(g->wait_handle_mutex_);
        g->wait_handle.resume_value = Value::makeNull();
        vm_->scheduler_->unpark(g);
      }
      // Main-fiber channel waiters (channel_wait_map_) too.
      vm_->resumeChannelWait(channel_id);
    }
    // Clean up closed channels with empty queues
    for (auto ci = channels_.begin(); ci != channels_.end(); ) {
      if (ci->second->closed && ci->second->queue.empty()) {
        ci = channels_.erase(ci);
      } else {
        ++ci;
      }
    }
  }

  return Value::makeNull();
}

void ConcurrencyBridge::checkTimers() {
  // Legacy entry point, still called from EventListener/VM timer-check
  // hooks. The old Timer-list machinery here was never populated (no
  // producers) and its would-be callback path invoked the VM from this
  // thread - a boundary violation under the A+C model. Live timers are
  // Interval/Timeout heap objects whose worker threads push TIMER_FIRE
  // events into the EventQueue; the VM thread drains them in
  // processPendingEvents. Nothing to do here anymore.
}

// ============================================================================

// ============================================================================

bool ConcurrencyBridge::isThreadCompleted(uint32_t thread_id) {
  std::lock_guard<std::mutex> lock(completed_threads_mutex_);
  return completed_threads_.count(thread_id) > 0;
}

void ConcurrencyBridge::markThreadCompleted(uint32_t thread_id) {
  std::lock_guard<std::mutex> lock(threads_mutex_);
  std::lock_guard<std::mutex> completed_lock(completed_threads_mutex_);
  completed_threads_.insert(thread_id);

  auto it = thread_info_.find(thread_id);
  if (it != thread_info_.end()) {
    it->second.state = ThreadState::COMPLETED;
    it->second.completed_at = std::chrono::steady_clock::now();
  }
}

void ConcurrencyBridge::clearThreadCompletion(uint32_t thread_id) {
  std::lock_guard<std::mutex> lock(completed_threads_mutex_);
  completed_threads_.erase(thread_id);
}

std::vector<uint32_t> ConcurrencyBridge::getCompletedThreadIds() {
  std::lock_guard<std::mutex> lock(completed_threads_mutex_);
  std::vector<uint32_t> result(completed_threads_.begin(), completed_threads_.end());
  return result;
}

bool ConcurrencyBridge::cleanupThread(uint32_t thread_id) {
  std::lock_guard<std::mutex> lock(threads_mutex_);
  
  auto it = active_threads_.find(thread_id);
  if (it == active_threads_.end()) {
    return false;  // Thread not found
  }

  // Verify it's completed
  {
    std::lock_guard<std::mutex> completed_lock(completed_threads_mutex_);
    if (completed_threads_.count(thread_id) == 0) {
      return false;  // Thread not completed yet
    }
  }

  // Join and remove the thread
  if (it->second.joinable()) {
    it->second.join();
  }
  active_threads_.erase(it);

  // Update thread_info
  auto info_it = thread_info_.find(thread_id);
  if (info_it != thread_info_.end()) {
    info_it->second.state = ThreadState::JOINED;
  }
  thread_info_.erase(thread_id);

  // Remove mailbox
  thread_mailboxes_.erase(thread_id);

  // Clear completion tracking
  {
    std::lock_guard<std::mutex> completed_lock(completed_threads_mutex_);
    completed_threads_.erase(thread_id);
  }

  return true;
}

int ConcurrencyBridge::cleanupCompletedThreads() {
  std::lock_guard<std::mutex> lock(threads_mutex_);
  
  int cleaned = 0;
  std::vector<uint32_t> to_cleanup;

  // Get list of completed threads to clean
  {
    std::lock_guard<std::mutex> completed_lock(completed_threads_mutex_);
    for (uint32_t thread_id : completed_threads_) {
      auto it = active_threads_.find(thread_id);
      if (it != active_threads_.end()) {
        to_cleanup.push_back(thread_id);
      }
    }
  }

  // Clean up each thread
  for (uint32_t thread_id : to_cleanup) {
    auto it = active_threads_.find(thread_id);
    if (it != active_threads_.end() && it->second.joinable()) {
      it->second.join();
      active_threads_.erase(it);
      cleaned++;

      // Update thread_info
      auto info_it = thread_info_.find(thread_id);
      if (info_it != thread_info_.end()) {
        info_it->second.state = ThreadState::JOINED;
      }

      // Remove mailbox
      thread_mailboxes_.erase(thread_id);
    }
  }

  // Clear all from completed set
  {
    std::lock_guard<std::mutex> completed_lock(completed_threads_mutex_);
    completed_threads_.clear();
  }

  return cleaned;
}

} // namespace havel::compiler
