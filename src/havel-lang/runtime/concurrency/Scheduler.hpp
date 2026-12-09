#include "havel-lang/common/Export.hpp"
#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../core/Value.hpp"

namespace havel::compiler {

using ::havel::core::Value;

class BytecodeChunk;

/**
 * FiberPriority - Execution priority for scheduler
 *
 * Hotkeys get immediate execution (prepended to front of hotkey queue)
 * Normal fibers run FIFO after hotkeys
 * Background fibers run when nothing else is pending
 */
enum class FiberPriority : uint8_t {
    HOTKEY = 0, // Immediate execution (keyboard/mouse interrupts)
    NORMAL = 1, // Standard cooperative tasks
    BACKGROUND = 2 // Low-priority background work
};

enum class HotkeyPolicy : uint8_t {
    Drop = 0,      // If goroutine is pending, skip this trigger (default for keys)
    Replace = 1,   // If goroutine is pending, reset it with fresh args and requeue
    Queue = 2,     // Always spawn/requeue - old behavior (legacy)
    Coalesce = 3   // If goroutine is pending, update its args in-place (for mouse/scroll)
};

/**
 * Scheduler - Cooperative Goroutine Scheduler for Havel VM
 *
 * DIFFERS from traditional M:N (Go) scheduler:
 * - No OS threads spawned
 * - Single VM thread drives execution
 * - Goroutines are bytecode execution contexts (not arbitrary functions)
 * - Suspension-based (not preemptive)
 *
 * Design:
 * - VM calls scheduler->pickNext() to get next goroutine to run
 * - VM executes ONE instruction, then yields back to scheduler
 * - Scheduler parks goroutines on channel/timer/thread waits
 * - Event queue wakes parked goroutines via unpark()
 *
 * Priority queues:
 * - hotkey_queue_: Prepended for immediate interrupt-style execution
 * - runnable_queue_: Standard FIFO for normal cooperative tasks
 * - background_queue_: Only runs when higher priority queues empty
 */
class HAVEL_EXPORT Scheduler {
public:
  enum class GoroutineState {
    Created,         // Just spawned, not yet runnable
    Runnable,        // Ready to execute next instruction
    Running,         // Currently executing (in VM)
    Suspended,       // Parked (waiting on channel/timer/thread/sleep)
    Done             // Execution finished
  };

enum class SuspensionReason {
    None = 0,
    ChannelWait, // Suspended on recv() from empty channel
    ThreadWait, // Suspended on thread.join()
    SleepWait, // Suspended on sleep()
    TimerWait, // Suspended on timeout/interval await
    HotkeyWait, // Parked waiting for next hotkey trigger (persistent)
    CoroutineWait, // Suspended on coroutine await
    ChannelSendWait, // Suspended on send() to full channel
    AWAIT, // Fiber parked on a fiber-suspending host call (async cxx bridge)
    Yield // Suspended on YIELD opcode
};

// AwaitableType - identifies what a goroutine is awaiting
// Used by WaitHandle to generalize suspension context
enum class AwaitableType : uint8_t {
    NONE = 0,
    SLEEP,        // Sleeping until deadline
    THREAD_JOIN,  // Waiting for thread completion
    CHANNEL_RECV, // Waiting for data on channel
    CHANNEL_SEND, // Waiting for space on channel
    TIMER_WAIT,   // Waiting for interval/timeout fire
    COROUTINE,    // Waiting for coroutine completion
    EXTERNAL      // External system parked this goroutine
};

// WaitHandle - unified suspension context for a goroutine
// Replaces ad-hoc waiting_for_thread/waiting_for_channel/resume_at_time fields
// State machine: NONE -> (SLEEP|THREAD_JOIN|CHANNEL_RECV|CHANNEL_SEND|TIMER_WAIT|COROUTINE|EXTERNAL) -> NONE
struct WaitHandle {
    AwaitableType type = AwaitableType::NONE;
    uint32_t target_id = 0;  // thread_id, channel_id, interval_id, timeout_id, coroutine_id
    Value resume_value;      // Value to push on stack when resuming from await
    std::chrono::steady_clock::time_point deadline{}; // For SLEEP

    void clear() {
        type = AwaitableType::NONE;
        target_id = 0;
        resume_value = Value::makeNull();
        deadline = {};
    }

    // State machine transitions
    bool is_waiting() const { return type != AwaitableType::NONE; }

    // True when this goroutine's resume arrives as an EVENT (not a
    // deadline): a completion/channel/thread/timer/coroutine notification
    // pushed from another thread. The single source of truth for
    // "does skipping a scheduler tick risk eating this waiter's
    // delivery?" — every wait-state check (hasPendingWork,
    // suspendedAwaitingResume) must derive from this predicate instead
    // of hand-maintaining the enum list. An incomplete hand-written list
    // was the root cause of the pump-starvation bug (dbe9f3a99: SLEEP
    // counted, EXTERNAL not) and the queued-fire bug (c5ccbf0f:
    // timer_id ignored).
    //
    // True when this wait's resume arrives as an EVENT (not a deadline):
    // a completion/channel/thread/timer/coroutine notification pushed
    // from another thread or from a completing goroutine.
    //
    // This is the single source of truth for "does resuming this waiter
    // need a resume value delivered?". Every such check must derive from
    // this predicate instead of hand-maintaining an enum list: a
    // hand-written list that missed THREAD_JOIN silently dropped the
    // joined goroutine's result, and two such lists in the same VM
    // disagreed about which types they covered.
    bool awaiting_event() const {
        switch (type) {
        case AwaitableType::EXTERNAL:
        case AwaitableType::CHANNEL_RECV:
        case AwaitableType::CHANNEL_SEND:
        case AwaitableType::THREAD_JOIN:
        case AwaitableType::TIMER_WAIT:
        case AwaitableType::COROUTINE:
            return true;
        case AwaitableType::SLEEP:
        case AwaitableType::NONE:
            return false;
        }
        return false; // unreachable; default-safe for new enum values
    }
    void set_sleep(uint32_t timer_id, std::chrono::steady_clock::time_point dl) {
        type = AwaitableType::SLEEP;
        target_id = timer_id;
        deadline = dl;
    }
    
    void set_thread_join(uint32_t thread_id) {
        type = AwaitableType::THREAD_JOIN;
        target_id = thread_id;
    }
    
    void set_channel_recv(uint32_t channel_id) {
        type = AwaitableType::CHANNEL_RECV;
        target_id = channel_id;
        resume_value = Value::makeNull(); // placeholder, replaced on resume
    }
    
    void set_channel_send(uint32_t channel_id) {
        type = AwaitableType::CHANNEL_SEND;
        target_id = channel_id;
    }
    
    void set_timer_wait(uint32_t timer_id) {
        type = AwaitableType::TIMER_WAIT;
        target_id = timer_id;
    }
    
    void set_coroutine_wait(uint32_t coro_id) {
        type = AwaitableType::COROUTINE;
        target_id = coro_id;
    }
    
    void set_external(uint32_t id) {
        type = AwaitableType::EXTERNAL;
        target_id = id;
    }
    
    void set_resume_value(Value v) {
        resume_value = std::move(v);
    }
    
    Value take_resume_value() {
        Value v = std::move(resume_value);
        resume_value = Value::makeNull();
        return v;
    }
};

  /**
   * Goroutine - Bytecode execution context
   *
   * Each goroutine is an execution state for a single function/task.
   * The VM executes bytecode instructions for the current goroutine,
   * then yields back to scheduler to pick the next runnable goroutine.
   */
  struct Goroutine {
    // Identity
    uint32_t id;
    std::string name;

    // Single source of truth for "what to execute".
    // The Value carries its own chunk context (via RuntimeClosure::chunk_ref)
    // so the scheduler never needs to consult VM::current_chunk to resume.
    Value callable;
    // For persistent hotkeys: the "armed" callable to re-run on each trigger.
    // Equals `callable` for normal goroutines; hotkey swap paths overwrite this.
    Value hotkey_callable;

    // Execution identity (derived from `callable` by VM at resume time; cached
    // here for JIT path and debug logs). Do NOT set directly - always populate
    // via VM::resolveCallable().
    uint32_t function_id = 0;          // Which function's bytecode (required)
    uint32_t closure_id = 0;           // Closure context (for upvalues)
    uint32_t ip;                       // Instruction pointer (resume position)
    std::vector<Value> stack;          // VM operand stack
    std::vector<Value> locals;         // Local variable storage
    
    
    // When this goroutine is executing, its state is kept in sync between
    // the fiber and the VM's global execution state via load/save methods
    class Fiber* fiber = nullptr;      
    
    // Goroutine state machine (atomic for lock-free cross-thread reads)
    std::atomic<GoroutineState> state;
    std::atomic<SuspensionReason> suspension_reason;  // Atomic: read/written by VM and event threads

    // Unified suspension context (what we're waiting for)
    // CAUTION: Multi-field struct accessed concurrently. Use wait_handle_mutex_ for protection.
    WaitHandle wait_handle;
    std::mutex wait_handle_mutex_;  // Protects wait_handle from concurrent access

    // Result of this goroutine's callable, published when it completes.
    // A goroutine parked on THREAD_JOIN reads it to deliver the joined
    // goroutine's return value. Without it the join resumed with the NULL
    // placeholder the THREAD_JOIN opcode pushed and the result was lost.
    // Guarded by completion_mutex_; Value is a NaN-boxed POD, so the copy
    // itself cannot throw.
    Value completion_result = Value::makeNull();
    bool has_completion_result = false;
    std::mutex completion_mutex_;

    // Timing information
    std::chrono::steady_clock::time_point created_time;
    uint64_t instructions_executed = 0;
static constexpr uint64_t DEFAULT_MAX_INSTRUCTIONS = 10000;
 static constexpr uint64_t HOTKEY_MAX_INSTRUCTIONS = 100000;
	uint64_t max_instructions_per_tick = DEFAULT_MAX_INSTRUCTIONS;

	// Metadata
	uint32_t parent_id; // Parent goroutine ID (if spawned by another)

	// Execution priority (controls scheduler queue selection)
	FiberPriority priority = FiberPriority::NORMAL;

	// Whether this goroutine owns its fiber (and should delete it on destruction).
	// False for main script fiber which is owned by ExecutionEngine.
	bool owns_fiber = true;

    // Persistent goroutine: re-suspend instead of Done on completion
    // Used by hotkey system to avoid per-press goroutine allocation
    bool persistent = false;
    // Channel-iterator suspension marker (ITER_NEXT channel branch in
    // VMCollections.cpp pushes a Pending placeholder before parking).
    // deliverResumeValue scans the stack for that placeholder ONLY when
    // this flag is set - unrelated Pending values (async host calls) on
    // the stack of an ordinary channel receive must not be mistaken for
    // the iterator marker.
    bool channel_iter_pending = false;
  // Hotkey reset fields (stored from registration for reuse)
  std::vector<Value> hotkey_args;
    HotkeyPolicy hotkey_policy = HotkeyPolicy::Drop;
    std::string hotkey_alias;
bool hotkey_direct_thunk = false; // true if DirectCallThunk exists for this callback
uint32_t hotkey_callback_id = 0; // CallbackId for looking up DirectCallThunk
    // Timing: when this goroutine was last enqueued (for queue delay measurement)
    std::chrono::steady_clock::time_point queued_at;
    
    // hotkey_retrigger flag - LIFECYCLE CONTRACT:
    // ============================================
    // SET BY: wakeHotkey() when a new trigger arrives while goroutine is Running/Runnable
    //   - memory_order_release to make trigger visible to VM
    //   - Does NOT immediately abort current execution
    //   - Allows completion of current hotkey run (mid-loop), then automatically re-run
    //
    // READ BY: Fiber/VM execution engine at end of hotkey body (in loop/frame check)
    //   - memory_order_acquire to see the flag from wakeHotkey()
    //   - If true: reset goroutine state and re-run from start with new args
    //   - Then MUST clear flag (store false) before re-executing
    //
    // CLEARED BY: External code (Fiber.cpp or VM loop) after processing retrigger
    //   - CRITICAL: must use memory_order_release when clearing
    //   - If not cleared: subsequent triggers will not work (flag stuck true)
    //   - If not seen: triggers are silently dropped
    //
    // CONTRACT VIOLATION SYMPTOMS:
    //   - Hotkey runs once then ignores all subsequent presses → flag not cleared
    //   - Hotkey never runs on trigger → flag not set or not visible
    //   - Crashes on stale data → flag persist across wrong contexts
    //
    std::atomic<bool> hotkey_retrigger{false};
    uint32_t hotkey_condition_callback_id = 0;

    // Conditional hotkey reactivity: which variables the condition depends on,
    // last evaluated result (for edge-triggered grab/ungrab), and alias
    std::unordered_set<std::string> hotkey_condition_deps;
    bool hotkey_condition_last_result = false;
    std::string hotkey_condition_alias;
    // HotkeyModule id of the owning hotkey context. Two hotkeys can share the
    // same alias/key string (one per `when` branch); only the id identifies a
    // single registration, so grab updates are routed through it.
    std::string hotkey_id;
    // IO-side hotkey id of the OS registration backing this hotkey (0 when
    // there is no HotkeyManager, e.g. headless). Grab updates must use this:
    // aliases are shared between duplicate registrations of the same key.
    int hotkey_os_id = 0;

  // Update goroutine: periodic goroutine managed by scheduler
  uint32_t update_interval_ms = 0;
  uint64_t update_callback_id = 0; // GC external root ID (from registerCallback), 0 = none

    explicit Goroutine(uint32_t id_, const std::string& name_ = "", FiberPriority prio = FiberPriority::NORMAL, bool owns_fiber_ = true)
        : id(id_), name(name_), ip(0),
          state(GoroutineState::Created), suspension_reason{SuspensionReason::None},
          created_time(std::chrono::steady_clock::now()),
          max_instructions_per_tick(prio == FiberPriority::HOTKEY ? HOTKEY_MAX_INSTRUCTIONS : DEFAULT_MAX_INSTRUCTIONS),
          parent_id(0),
          priority(prio),
          owns_fiber(owns_fiber_) {}

    ~Goroutine(); // Defined in .cpp to avoid Fiber dependency
  };

  // Singleton interface
  static Scheduler& instance();

  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;

  // ===== Goroutine Lifecycle =====

  /**
   * Spawn a new goroutine from any callable Value.
   *
   * The Value (closure, function object, or host function) is the single
   * source of identity for the goroutine. It carries its own chunk context
   * (via RuntimeClosure::chunk_ref) so the scheduler never needs to consult
   * VM::current_chunk at resume time.
   *
   * @param callable  Value pointing to the function/closure to execute
   * @param args      Arguments to pass to the callable
   * @param name      Human-readable name for diagnostics
   * @param priority  Scheduling priority
   * @return          Goroutine ID (0 on failure)
   */
  uint32_t spawn(Value callable, const std::vector<Value>& args,
                 const std::string& name = "",
                 FiberPriority priority = FiberPriority::NORMAL);

  /**
   * spawnHotkey - same as spawn() with HOTKEY priority (prepended to hotkey
   * queue for immediate execution on next pickNext()).
   */
  uint32_t spawnHotkey(Value callable, const std::vector<Value>& args,
                        const std::string& name = "") {
    return spawn(std::move(callable), args, name, FiberPriority::HOTKEY);
  }

  /**
   * Legacy spawnHotkey overloads - same bridge behavior as the legacy
   * spawn(function_id, closure_id, ...) overload. Used by test_scheduler_rig.
   */
  uint32_t spawnHotkey(uint32_t function_id, const std::vector<Value>& args,
                       uint32_t closure_id = 0, const std::string& name = "") {
    return spawn(function_id, args, closure_id, name, FiberPriority::HOTKEY);
  }

  /**
   * Legacy spawn (function_id + closure_id) - bridges to spawn(Value).
   *
   * Builds a Value::makeFunctionObjId or Value::makeClosureId from the
   * numeric IDs and delegates. Prefer the Value-based spawn() in new code.
   * This overload exists for the test_scheduler_rig.cpp unit tests that
   * don't have a real VM chunk to draw Values from.
   */
  uint32_t spawn(uint32_t function_id, const std::vector<Value>& args,
                 uint32_t closure_id = 0, const std::string& name = "",
                 FiberPriority priority = FiberPriority::NORMAL) {
    Value v = closure_id > 0 ? Value::makeClosureId(closure_id)
                            : Value::makeFunctionObjId(function_id);
    return spawn(std::move(v), args, name, priority);
  }

  /**
   * Get the currently executing goroutine
   *
   * Only valid during VM execution (between VM.executeStep() calls).
   * Returns nullptr if no goroutine is running.
   */
  Goroutine* current();

  /**
   * Get a goroutine by ID
   *
   * @param id Goroutine ID
   * @return Pointer to goroutine (or nullptr if not found)
   */
  Goroutine* get(uint32_t id);

  // ===== Execution Control =====

  /**
   * Pick the next runnable goroutine
   *
   * Called by VM at start of each cycle to decide what to run next.
   * Priority: hotkey > normal > background
   * - Returns nullptr if no runnable goroutines (all sleeping/suspended)
   * - Does NOT modify state (VM must set Running)
   *
   * @return Next goroutine to run (or nullptr)
   */
  Goroutine* pickNext();

  /**
   * Suspend the current goroutine
   *
   * Called by VM when goroutine hits a blocking point:
   * - recv() on empty channel → suspend with ChannelWait
   * - thread.join() → suspend with ThreadWait
   * - sleep(ms) → suspend with SleepWait
   *
   * MUST be followed by yielding back to event loop.
   * VM will pick different goroutine on next step.
   *
   * @param g Goroutine to suspend (usually = current())
   * @param reason Why it's suspended
   */
  void suspend(Goroutine* g, SuspensionReason reason);

  /**
   * Wake a suspended goroutine
   *
   * Called from event queue by:
   * - Timer callbacks (sleep completion)
   * - Channel senders (message arrived)
   * - Thread completion callbacks
   *
   * Moves goroutine from Suspended → Runnable.
   * VM will pick it up on next pickNext().
   *
   * @param g Goroutine to wake (must be Suspended)
   */
    void unpark(Goroutine* g);

    /**
     * Find a suspended goroutine waiting on a specific awaitable target.
     * Used by event handlers to locate the goroutine to unpark.
     * Linear scan of suspended goroutines (can be indexed later for perf).
     *
     * @param type The awaitable type to match
     * @param target_id The target ID to match (thread_id, channel_id, etc.)
     * @return Goroutine pointer or nullptr if not found
     */
    Goroutine* findGoroutineByWaitTarget(AwaitableType type, uint32_t target_id);

    /**
     * Publish a completed goroutine's result and wake every goroutine
     * parked on a THREAD_JOIN of it.
     *
     * The join waiter carries the joined goroutine's id in its
     * wait_handle.target_id, so the waiter is found the same way a channel
     * or timer waiter is. The result is copied into the waiter's
     * resume_value BEFORE it is unparked, so the resume path can deliver it
     * like any other awaitable result.
     *
     * @param completed The goroutine that just finished
     * @param result Its return value (null when it returned nothing)
     */
    void publishCompletion(Goroutine* completed, Value result);

    /**
     * Read a completed goroutine's result.
     *
     * @return true when the goroutine published a result; `out` receives it
     */
    bool readCompletion(Goroutine* g, Value& out) const;

    /**
     * Find the goroutine that owns a specific fiber.
     * Used by event handlers that only have a Fiber* reference.
     *
     * @param fiber The fiber to search for
     * @return Goroutine pointer or nullptr if not found
     */
    Goroutine* findGoroutineByFiber(Fiber* fiber);

    // Iterate goroutines with an active conditional hotkey condition
    // Calls fn(g) for each goroutine where hotkey_condition_callback_id != 0
    void forEachConditionalHotkey(std::function<void(Goroutine*)> fn);
    /**
     * Get all GC roots from all goroutines for garbage collection
     * Scans stacks and locals of all goroutines regardless of state
     */
    std::vector<Value> getGCRoots() const;
    void forEachGoroutine(std::function<void(Goroutine*)> fn);

    // ===== Scheduler Lifecycle =====

  void start();
  void stop();
  bool isRunning() const { return running_.load(); }

  /**
   * Wait for all goroutines to complete
   *
   * Blocks calling thread until all goroutines are Done.
   * Used for shutdown synchronization.
   */
  void waitAll();

  bool isVMThread() const {
    return std::this_thread::get_id() == vm_thread_id_;
  }

  // ===== Diagnostics =====

  static const char* goroutineStateString(GoroutineState s) {
    switch (s) {
      case GoroutineState::Created: return "Created";
      case GoroutineState::Runnable: return "Runnable";
      case GoroutineState::Running: return "Running";
      case GoroutineState::Suspended: return "Suspended";
      case GoroutineState::Done: return "Done";
      default: return "Unknown";
    }
  }

  static const char* suspensionReasonString(SuspensionReason r) {
    switch (r) {
      case SuspensionReason::None: return "None";
      case SuspensionReason::ChannelWait: return "ChannelWait";
      case SuspensionReason::ThreadWait: return "ThreadWait";
      case SuspensionReason::SleepWait: return "SleepWait";
      case SuspensionReason::TimerWait: return "TimerWait";
      case SuspensionReason::HotkeyWait: return "HotkeyWait";
      case SuspensionReason::CoroutineWait: return "CoroutineWait";
      case SuspensionReason::ChannelSendWait: return "ChannelSendWait";
      default: return "Unknown";
    }
  }

  static const char* awaitableTypeString(AwaitableType t) {
    switch (t) {
      case AwaitableType::NONE: return "None";
      case AwaitableType::SLEEP: return "Sleep";
      case AwaitableType::THREAD_JOIN: return "ThreadJoin";
      case AwaitableType::CHANNEL_RECV: return "ChannelRecv";
      case AwaitableType::CHANNEL_SEND: return "ChannelSend";
      case AwaitableType::TIMER_WAIT: return "TimerWait";
      case AwaitableType::COROUTINE: return "Coroutine";
      case AwaitableType::EXTERNAL: return "External";
      default: return "Unknown";
    }
  }

  static const char* fiberPriorityString(FiberPriority p) {
    switch (p) {
      case FiberPriority::HOTKEY: return "Hotkey";
      case FiberPriority::NORMAL: return "Normal";
      case FiberPriority::BACKGROUND: return "Background";
      default: return "Unknown";
    }
  }

  static const char* hotkeyPolicyString(HotkeyPolicy p) {
    switch (p) {
      case HotkeyPolicy::Drop: return "Drop";
      case HotkeyPolicy::Replace: return "Replace";
      case HotkeyPolicy::Queue: return "Queue";
      case HotkeyPolicy::Coalesce: return "Coalesce";
      default: return "Unknown";
    }
  }

  size_t goroutineCount() const;
  size_t runnableCount() const;
  size_t suspendedCount() const;

  // True if any goroutine is parked in Suspended+HotkeyWait (a registered
  // persistent hotkey awaiting its next trigger). Such goroutines are woken
  // asynchronously by the input listener thread, so the driving loop must
  // stay alive while any exist instead of treating them as a deadlock.
  bool hasHotkeyWaitSuspended() const;

  // Attach a Fiber to a goroutine by ID
  void attachFiber(uint32_t goroutine_id, Fiber* fiber);

  // Register the main script as a goroutine
  void registerMainGoroutine(Goroutine* g);

  // Register a goroutine with the scheduler (adds to map and queue)
  void registerGoroutine(Goroutine* g);

  // Get the next available goroutine ID (increments counter)
  uint32_t nextGoroutineId() { return next_goroutine_id_++; }

  void incrementNextGoroutineId();

  void yield(Goroutine* g);
  // Yield current goroutine and allow other goroutines to run
  void yieldCurrentAndCheckTimers();
  void clearCurrent();
void setCurrent(Goroutine* g) { current_.store(g, std::memory_order_release); }
  // Add a pre-created Action Fiber to the scheduler with priority
  void addActionFiber(Fiber* fiber, FiberPriority priority = FiberPriority::NORMAL);

    // Enqueue a goroutine to the back of its priority queue
    void enqueue(Goroutine* g);

    // Re-enqueue an existing goroutine to front of its priority queue
    // Used by persistent hotkey goroutines to avoid per-press allocation
    void requeueFront(Goroutine* g);
  // Re-queue without a state change (see the .cpp for why Created matters).
  void requeuePreservingState(Goroutine* g);

    // Wake a persistent hotkey goroutine according to its policy
    // Returns true if the goroutine was woken/requeued, false if dropped.
    // `caller` tags the wake source in the debug log so input storms can be
    // attributed (os-callback / conditional-os-callback / cond-dep-change /
    // wakeHotkeyByAlias).
    bool wakeHotkey(Goroutine* g, const std::vector<Value>& newArgs = {}, const char* caller = nullptr);

    // Cheap pending check: true if the goroutine is already queued (Created),
    // about to run (Runnable), or executing (Running). Under bursty input
    // (wheel storms) callers can coalesce a redundant trigger - a Drop-policy
    // wakeHotkey would drop it anyway - without touching the run queues.
    bool isHotkeyPending(uint32_t gid) const;

    // Wake persistent hotkey goroutines matching the given alias
    // Used by hotkey.trigger() to reach persistent goroutines without HotkeyManager
    bool wakeHotkeyByAlias(const std::string& alias);

    // Complete a fiber-suspending host call (AwaitableType::EXTERNAL).
    // Stashes the VM-side-built result in the parked goroutine's
    // wait_handle and unparks it; unmatched tokens drop harmlessly.
    // Must run on the VM thread (the deferToVM delivery side).
    bool resumeExternalWithValue(uint32_t token, Value result);

    // Deliver a computed async-host-call result whose waiter vanished at
    // delivery time (resumeExternalWithValue found no parked goroutine
    // carrying the token — e.g. the token raced a re-park that had not
    // yet registered its wait_handle, or the delivery ran between the
    // goroutine's suspension record and its wait_handle write). The
    // result is kept here so a later sweep can hand it to the goroutine
    // that parks on the same token; without this the completion is lost
    // forever and the goroutine sleeps until process shutdown.
    void stashAbandonedExternal(uint32_t token, Value result);

    // Sweep parked EXTERNAL goroutines whose token now has a stashed
    // result: deliver it (set_resume_value + unpark), erase the stash.
    // Returns how many goroutines were revived. Cheap: runs under
    // goroutines_mutex_ once, compares against the (tiny) stash map.
    size_t sweepAbandonedExternals();

    // Count suspended goroutines awaiting an event-driven resume that
    // still matters for script completion (async host calls, channel
    // waits) - i.e. excluding persistent hotkey/update goroutines,
    // which park forever by design and must not keep a finished
    // script's scheduler loop spinning.
    size_t suspendedAwaitingResume() const;
    // True only when a genuine lost-wakeup shape exists among suspended
    // goroutines: a non-persistent sleeper whose deadline is already past
    // (wakeSleepingGoroutines should have fired), or a non-persistent
    // Suspended goroutine with NO wait target at all (type NONE + reason
    // None - the lost-FFI-resume shape: parked with nothing that will
    // ever wake it). Persistent hotkey goroutines parked in HotkeyWait
    // are by design and never count. This is the predicate the
    // STALL diagnostics gate on, so a fully-idle hotkey daemon (every
    // goroutine Suspended+HotkeyWait) stays quiet instead of logging a
    // false stall every second.
    bool hasStallIndicator() const;

    // Find a persistent goroutine by its hotkey alias
    // Returns nullptr if not found
    Goroutine* getHotkeyByAlias(const std::string& alias);

    // Remove a persistent hotkey goroutine by alias
    // Returns true if the goroutine was found and removed
    bool removeHotkeyByAlias(const std::string& alias);

    // Change the hotkey policy on a goroutine at runtime
    void setHotkeyPolicy(Goroutine* g, HotkeyPolicy policy);

    void setDefaultTickInstructions(uint64_t normal, uint64_t hotkey) {
        default_tick_instructions_ = normal;
        hotkey_tick_instructions_ = hotkey;
    }
    uint64_t defaultTickInstructions() const { return default_tick_instructions_; }
    uint64_t hotkeyTickInstructions() const { return hotkey_tick_instructions_; }

  // Query the hotkey policy on a goroutine
  HotkeyPolicy getHotkeyPolicy(Goroutine* g) const;

  // Count persistent hotkey goroutines
  size_t hotkeyCount() const;

  // Count active (Running/Runnable/Created) persistent hotkey goroutines
  size_t activeHotkeyCount() const;

  // Count suspended persistent hotkey goroutines
  size_t suspendedHotkeyCount() const;

  // Collect aliases of all persistent hotkey goroutines
  std::vector<std::string> getHotkeyAliases() const;

  // Check if there are runnable fibers
    bool hasRunnableFibers() const;

  struct GoroutineInfo {
    uint32_t id = 0;
    std::string name;
    std::string state;
    std::string suspension_reason;
    std::string priority;
    std::string wait_type;
    uint32_t wait_target_id = 0;
    bool persistent = false;
    std::string hotkey_alias;
    std::string hotkey_policy;
    uint32_t parent_id = 0;
    uint64_t instructions_executed = 0;
    uint32_t ip = 0;
    bool has_fiber = false;
    uint32_t fiber_id = 0;
    std::string fiber_state;
    std::string fiber_suspension_reason;
    size_t fiber_call_stack_depth = 0;
    size_t fiber_stack_size = 0;
    bool fiber_had_error = false;
    std::string fiber_error_message;
  };

  struct SchedulerSummary {
    bool running = false;
    size_t goroutine_count = 0;
    size_t runnable_count = 0;
    size_t suspended_count = 0;
    size_t done_count = 0;
    size_t created_count = 0;
    size_t running_count = 0;
    size_t hotkey_count = 0;
    size_t active_hotkey_count = 0;
    size_t suspended_hotkey_count = 0;
    size_t hotkey_queue_size = 0;
    size_t normal_queue_size = 0;
    size_t background_queue_size = 0;
    size_t deferred_hotkey_count = 0;
    size_t deferred_normal_count = 0;
    size_t deferred_background_count = 0;
    uint32_t current_goroutine_id = 0;
    uint64_t default_tick_instructions = 0;
    uint64_t hotkey_tick_instructions = 0;
  };

  std::vector<GoroutineInfo> getGoroutineList() const;
  SchedulerSummary getSchedulerSummary() const;
  GoroutineInfo getGoroutineInfoById(uint32_t id) const;

    // Wake sleeping goroutines whose resume_at_time has passed
    size_t wakeSleepingGoroutines();
    // Diagnostic: dump every goroutine's state + suspension reason + awaitable
    // type to the log. Gated behind HAVEL_TRACE_SCHED_STALL in the VM loop.
    void dumpGoroutineStates(const char* tag) const;

    // Earliest deadline among all sleeping goroutines. Empty optional if none sleeping.
    std::optional<std::chrono::steady_clock::time_point> nextSleepDeadline() const;

    // Cheap probe: does a scheduler tick have anything to do right now?
    // - a runnable/created goroutine queued (hasRunnableFibers)
    // - a deferred action pending (deferred_* queues; also covers the
    //   deferred_wakeup_fd_ pipe, which only receives bytes alongside
    //   a deferred post)
    // - a sleeping goroutine whose deadline has passed (wake pending)
    // - a goroutine suspended on an EVENT-DRIVEN awaitable (EXTERNAL
    //   async host call, channel, thread join, timer, coroutine): its
    //   resume arrives as an EventQueue event, and only the tick that
    //   drains that event (tickScheduler's event_queue_->processAll())
    //   unparks it. Skipping the tick while such a waiter exists
    //   starved exactly those goroutines (the completion sat in the
    //   queue unprocessed). The EventQueue side is checked by the tick
    //   driver (HavelEngine::tickGoroutines: eventQueue->size() > 0);
    //   this probe covers the scheduler-side state.
    // - an abandoned EXTERNAL park (resume computed but the wait target
    //   was gone at delivery): sweepAbandonedExternals() can deliver it.
    // Used by HavelEngine::processGoroutinesInline to skip the expensive
    // main-fiber save/restore when a single-threaded script (no siblings)
    // fires the yield callback from its dispatch loop.
    bool hasPendingWork() const {
      if (hasRunnableFibers()) return true;
      {
        std::lock_guard lock(deferred_mutex_);
        if (!deferred_hotkey_.empty() || !deferred_normal_.empty() ||
            !deferred_background_.empty()) {
          return true;
        }
      }
      {
        std::lock_guard lock(abandoned_external_mutex_);
        if (!abandoned_external_results_.empty()) return true;
      }
      if (suspendedAwaitingResume() > 0) return true;
      auto dl = nextSleepDeadline();
      return dl && *dl <= std::chrono::steady_clock::now();
    }

  // ===== Deferred VM Callbacks =====
  // Thread-safe queue for callbacks from non-VM threads (e.g. monitoring thread).
  // The VM thread drains these via drainDeferredCallbacks() each tick.
  // Each deferred action is a lambda that runs on the VM thread (safe to access VM internals).

  using DeferredAction = std::function<void()>;

  /// Schedule a callback on the VM thread at the given priority.
  /// Unlike deferToVM, schedule supports priority ordering.
  /// All dispatch (hotkeys, timers, watchers, signals) should route through this.
  void schedule(DeferredAction fn, FiberPriority priority = FiberPriority::NORMAL);

  void deferToVM(DeferredAction fn);

  int deferredWakeupFd() const { return deferred_wakeup_fd_; }

  /// Ping the eventfd so a blocking event-loop poll (which monitors
  /// deferredWakeupFd) returns immediately. Called when goroutines are
  /// made runnable outside the main loop (requeueFront/unpark) so hotkey
  /// triggers are not delayed until the poll times out.
  void notifyWakeup();

  /// Drains deferred callbacks in priority order (hotkey → normal → background).
  /// Default drains all priorities. Specify upTo to drain only up to a priority.
  /// e.g. drainDeferredCallbacks(FiberPriority::NORMAL) drains HOTKEY + NORMAL.
  size_t drainDeferredCallbacks(FiberPriority upTo = FiberPriority::BACKGROUND);

  // Remove Done goroutines from the map (prevents memory leak)
  // Called periodically by pickNext() and stop()
  // @return Number of goroutines removed
  size_t cleanupDoneGoroutines();

  // Remove a goroutine's raw pointer from all scheduling queues.
  // Caller must hold priority_mutex_.
  void removeFromQueues(Goroutine* g);

  // Debug assertion helper - returns true if priority_mutex_ is held by current thread
  // In release builds, always returns true (no-op)
  bool priority_mutex_owned() const;

  // Atomically mark a goroutine Done and purge it from all scheduling queues.
  // Use this instead of writing `g->state = Done` directly when the goroutine
  // may currently be enqueued (e.g. a hotkey cancel firing while parked for
  // the next trigger). Bare state writes without a queue purge leave a stale
  // pointer in the queue and trip the [POP-DONE] assertion in pickNext().
  // Safe to call from any thread; acquires priority_mutex_ internally.
  void markGoroutineDone(Goroutine* g);

  // Collect all update callback IDs for GC root cleanup
  std::vector<uint64_t> collectUpdateCallbackIds();

private:
  Scheduler();
  ~Scheduler();

  // State management
  std::atomic<bool> running_{false};
  std::atomic<bool> shutdown_{false};

  // LOCK ORDERING: priority_mutex_ must NEVER be acquired while holding
  // goroutines_mutex_. If both are needed, acquire priority_mutex_ first,
  // or release goroutines_mutex_ before calling yield()/unpark()/addActionFiber().
  //
  // THREAD-AFFINITY CONTRACT:
  // The scheduling queues (hotkey_queue_, runnable_queue_, background_queue_)
  // and the goroutines_ map are mutated primarily from the VM/scheduler
  // thread. The locks on these methods exist to defend against occasional
  // cross-thread producers (an input thread enqueueing a deferred hotkey
  // wake via wakeHotkeyByAlias -> unpark, or a worker host function calling
  // spawn). Cross-thread producers MUST go through deferred_* queues or
  // through these locked entry points. Helpers like removeFromQueues()
  // require the caller to already hold priority_mutex_; they intentionally
  // do not re-lock.

  // Goroutine storage and queues
  std::unordered_map<uint32_t, std::unique_ptr<Goroutine>> goroutines_;

  mutable std::mutex goroutines_mutex_;
  // Atomic: spawn() runs on the VM thread, but foreign threads can reach it
  // too - a detached timer thread calling invokeCallback whose script body
  // does `go { ... }` spawns from the timer thread. A plain uint32_t here
  // let two concurrent spawns read the same counter value: both got the
  // same gid, and goroutines_[gid] = std::move(g) in spawn() then silently
  // overwrote the first goroutine - its raw pointer stayed in the run
  // queues (pickNext/hasRunnableFibers) and the VM's current_, so the
  // first goroutine UAF'd and every hotkey-persistent goroutine that
  // collided died until restart.
  std::atomic<uint32_t> next_goroutine_id_{2}; // Start at 2 since ID 1 is reserved for main script

  // Priority queues: hotkey fibers are prepended (immediate), normal/fg fibers use FIFO
  std::deque<Goroutine*> hotkey_queue_;    // HOTKEY priority (prepended)
  std::deque<Goroutine*> runnable_queue_;  // NORMAL priority (FIFO)
  std::deque<Goroutine*> background_queue_; // BACKGROUND priority
  mutable std::mutex priority_mutex_;

  // Per-priority deferred action queues for unified scheduling
  // schedule(priority) and deferToVM() both feed into these.
  std::deque<DeferredAction> deferred_hotkey_;     // HOTKEY priority
  std::deque<DeferredAction> deferred_normal_;     // NORMAL priority
  std::deque<DeferredAction> deferred_background_; // BACKGROUND priority
  mutable std::mutex deferred_mutex_;
  int deferred_wakeup_fd_ = -1;

    // Current goroutine (the one VM is executing)
    std::atomic<Goroutine*> current_{nullptr};

    // Thread tracking for isVMThread() check
    std::thread::id vm_thread_id_;

  // Configurable tick instructions (set via setDefaultTickInstructions)
  uint64_t default_tick_instructions_ = Goroutine::DEFAULT_MAX_INSTRUCTIONS;
  uint64_t hotkey_tick_instructions_ = Goroutine::HOTKEY_MAX_INSTRUCTIONS;

  // Results of async host calls whose waiter was missing at delivery
  // time (resumeExternalWithValue unmatched). Keys are the Pending
  // tokens the goroutine parked on. Populated by stashAbandonedExternal,
  // drained by sweepAbandonedExternals. Small by construction: one entry
  // per actually-lost delivery, and the sweep erases on revival.
  std::unordered_map<uint32_t, Value> abandoned_external_results_;
  mutable std::mutex abandoned_external_mutex_;
};

}  // namespace havel::compiler