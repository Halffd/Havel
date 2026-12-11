#pragma once

#include <queue>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <unordered_map>
#include <memory>
#include <utility>
#include "havel_platform.h"
#if !HAVEL_PLATFORM_WINDOWS
// eventfd is a Linux interface with no Windows spelling: it turns a signal
// into a readable fd, which is how the main loop waits for a cross-thread
// wakeup. Windows uses a Win32 event object for the same job.
#include <sys/eventfd.h>
#include <unistd.h>
#else
#include <windows.h>
#endif
#include <atomic>

#include "utils/LockFreeQueue.hpp"
#include "havel-lang/core/Value.hpp"

namespace havel::compiler {

/**
 * EventType - Unified event system for all async sources
 *
 * All async operations (threads, timers, channels, variables) push events.
 * Main loop dispatches events to registered handlers.
 * Everything flows through the same queue, enabling backpressure/ordering.
 */
enum class EventType : uint8_t {
    THREAD_COMPLETE = 0,    // Thread finished execution
    VAR_CHANGED = 1,        // Global/local variable changed
    TIMER_FIRE = 2,         // Timer/timeout fired
    CHANNEL_SEND = 3,       // Channel message ready
    CHANNEL_RECV = 4,       // Channel receiver ready
    HOTKEY_TRIGGER = 5,     // Hotkey triggered (data1 = hotkey_id)
    ASYNC_HOST_COMPLETE = 6, // Blocking host call finished on a worker.
                            // data1 = pending token. ptr = AsyncCxxResult*
    FILE_READY = 7,        // Watched script file changed (auto-reload)
    LEGACY_CALLBACK = 255,  // Backward compat: callback in ptr field
};

// Type-erased C++ result cell crossing worker -> VM thread. shared_ptr
// so ownership is safe wherever the last reference dies (worker drop,
// queue drop, or the VM-side handler).
using AsyncCxxResult = std::shared_ptr<void>;

/**
 * Payload carried in Event::ptr for EventType::TIMER_FIRE.
 *
 * Timer producers historically pushed either
 * std::pair<Value, uint32_t> (closure, timer id) or
 * std::pair<CallbackId, uint32_t> (pinned callback id, timer id) depending
 * on which host function created the timer, while consumers cast to
 * whichever pair they expected. Because EventQueue::onEvent keeps ONE
 * handler per event type, the last registration won: VM::setEventQueue's
 * CallbackId handler and ExecutionEngine's Value handler overwrote each
 * other, so a CallbackId was reinterpreted as a closure Value and the
 * timer callback threw "Closure not found for call" on every tick.
 *
 * One struct, one cast. Producers set has_callback_id; consumers honour it.
 * Freed with `delete static_cast<TimerFirePayload*>(ptr)` everywhere.
 */
struct TimerFirePayload {
    core::Value closure;             // valid when has_callback_id == false
    uint32_t callback_id = 0;    // valid when has_callback_id == true
    uint32_t timer_id = 0;
    bool has_callback_id = false;

    // Set while this timer fire is queued but not yet dispatched.
    //
    // An interval schedules its next fire on a fixed period. If the
    // previous fire has not been dispatched yet (the body is still
    // running, or it is still queued behind other events), scheduling
    // another one piles up events: a body slower than the period then
    // accumulates a backlog that runs long after the interval was
    // supposed to have finished, and each queued body consumes the VM's
    // instruction budget again.
    //
    // The flag is cleared when the body has finished, so an interval
    // fires again only after its previous body completed. A timeout is
    // one-shot and leaves the flag alone.
    std::shared_ptr<std::atomic<bool>> in_flight;

    static TimerFirePayload fromClosure(core::Value v, uint32_t timerId) {
        return TimerFirePayload{.closure = std::move(v),
                                .callback_id = 0,
                                .timer_id = timerId,
                                .has_callback_id = false};
    }
    static TimerFirePayload fromCallbackId(uint32_t cbId, uint32_t timerId) {
        return TimerFirePayload{.closure = core::Value(),
                                .callback_id = cbId,
                                .timer_id = timerId,
                                .has_callback_id = true};
    }
};

/**
 * Event - Typed event with flexible payload
 *
 * Simple design for fast dispatch:
 * - type: identifies the event kind
 * - data: 2 uint32_t for most cases (thread_id, var_id, timer_id, etc.)
 * - ptr: for complex payloads (Channel*, Value*, etc.)
 */
struct Event {
    EventType type;
    uint32_t data1 = 0;
    uint32_t data2 = 0;
    void* ptr = nullptr;

    Event() : type(EventType::THREAD_COMPLETE) {}
    Event(EventType t) : type(t) {}
    Event(EventType t, uint32_t d1) : type(t), data1(d1) {}
    Event(EventType t, uint32_t d1, uint32_t d2) : type(t), data1(d1), data2(d2) {}
    Event(EventType t, uint32_t d1, void* p) : type(t), data1(d1), ptr(p) {}
};

/**
 * EventQueue - Unified non-blocking event queue
 *
 * Bridges between:
 * - OS threads (push events, never touch VM)
 * - Timers (push timer events)
 * - Channels (push channel events)
 * - Variables (push change events)
 * - Main event loop (dispatch events to handlers)
 *
 * Design Invariants:
 * 1. Only main thread calls processAll()
 * 2. Any thread can safely call push()
 * 3. Event handlers never call VM directly
 * 4. processAll() always completes (finite)
 * 5. Events processed FIFO order
 *
 * Non-blocking:
 * - push() does not block the VM thread
 * - processAll() drains queue and returns
 * - No condition variables involved
 */
class EventQueue {
public:
    using EventHandler = std::function<void(const Event&)>;
    using Callback = std::function<void()>; // Legacy callback type

    EventQueue();
    ~EventQueue();

    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;
    
    /**
     * Push an event to be handled in main event loop
     *
     * Thread-safe (can be called from any thread).
     * Never blocks. Always returns immediately.
     *
     * @param event The event to enqueue
     */
    void push(const Event& event);
    
    /**
     * DEPRECATED: Push a callback (legacy API - use push(Event) instead)
     *
     * Wraps callback in a LEGACY_CALLBACK event for backward compatibility.
     * Should only be used during migration from callback-based to event-based API.
     * Will be removed once all callers updated.
     *
     * @param cb Callback to execute
     */
    void push(Callback cb);

    /**
     * Submit blocking work to the callback worker pool (thread-safe).
     *
     * The job runs on a worker thread; it must not touch VM state,
     * Values, or the GC heap — C++ payload in, C++ result out. It
     * posts its result back via push(Event(ASYNC_HOST_COMPLETE, ...))
     * or deferToVM, never by invoking the VM directly.
     *
     * Goes directly onto callback_queue_ (not through events_), so
     * submission is immediate rather than waiting for the next
     * processAll() drain of LEGACY_CALLBACK events.
     */
    void postToWorker(Callback cb);

    /**
     * Register a handler for a specific event type
     *
     * Handlers are called during processAll() in order.
     * Only one handler per event type (replaces previous).
     * Handler should be fast and not block.
     *
     * @param type The event type to handle
     * @param handler Function to call when event occurs
     */
    void onEvent(EventType type, EventHandler handler);
    
    /**
     * Process all enqueued events and dispatch to handlers
     *
     * Should be called from main event loop (single-threaded context).
     * Drains current queue and executes all event handlers.
     * Does not block or yield.
     *
     * Order guaranteed: FIFO
     *
     * NOT re-entrant: a handler that calls back into the VM can reach
     * processAll() again (the VM's dispatch loop pumps pending events
     * between chunks). Dispatching from inside a handler then nests one
     * more VM call per queued event, and a timer that keeps firing while
     * its own callback runs drives the stack to the call-depth limit.
     * A nested call therefore returns without dispatching; the outer
     * drain picks the remaining events up when it loops.
     */
    void processAll();
    
    /**
     * Get current queue size (for diagnostics)
     *
     * Thread-safe read-only access.
     * Not guaranteed to be accurate due to async enqueuing.
     */
    uint32_t size() const;
    
    /**
     * Check if queue is empty (for diagnostics)
     */
    bool empty() const;
    
    /**
     * Clear all pending events (for shutdown)
     *
     * Should only be called during shutdown sequence.
     * Discards any pending events without executing handlers.
     */
    void clear();
    size_t getEventsCount(){
        return events_.unsafe_size();
    }

#if !HAVEL_PLATFORM_WINDOWS
    int wakeupFd() const { return wakeupFd_; }
#else
    // The Win32 counterpart of wakeupFd(). Returned as void* so this header
    // stays free of HANDLE for callers that never touch it.
    void* wakeupHandle() const { return wakeupEvent_; }
#endif

    void drainWakeup();
    
    /**
     * Shutdown callback worker threads gracefully
     * Should be called during application shutdown
     */
    void shutdownWorkers();

  bool isShutdown() const { return shutdown_workers_.load(std::memory_order_acquire); }

  bool hasHandler(EventType type) const {
    std::lock_guard<std::mutex> lock(handlers_mutex_);
    auto it = handlers_.find(static_cast<uint8_t>(type));
    return it != handlers_.end() && it->second;
  }

private:
    utils::LockFreeQueue<Event> events_;
    std::unordered_map<uint8_t, EventHandler> handlers_;
    mutable std::mutex handlers_mutex_;
#if !HAVEL_PLATFORM_WINDOWS
    int wakeupFd_ = -1;
#else
    HANDLE wakeupEvent_ = nullptr;
#endif
    void signalWakeup();
    
    // Worker thread pool for executing callbacks asynchronously
    std::vector<std::thread> callback_workers_;
    std::queue<Callback> callback_queue_;
    std::mutex callback_mutex_;
    std::condition_variable callback_cv_;
    std::atomic<bool> shutdown_workers_{false};

    // Guards against a re-entrant processAll(). A handler that calls
    // back into the VM reaches processAll() again through the VM's
    // dispatch loop (which pumps pending events between chunks). Without
    // the guard, each nested drain dispatches another event from inside
    // the previous handler's VM call, so the call depth grows with the
    // number of queued events - a timer that keeps firing while its own
    // callback runs drives the stack into the call-depth limit.
    //
    // Atomic (not a plain bool): the flag is written by whichever
    // thread drains the queue and read by any nested drain.
    std::atomic<bool> dispatching_{false};

    void initCallbackWorkers(size_t pool_size = 4);
    void callbackWorkerLoop();
};

}  // namespace havel::compiler
