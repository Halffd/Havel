#pragma once

#include "../../compiler/vm/VM.hpp"
#include "../../compiler/runtime/EventQueue.hpp"
#include "../../compiler/runtime/ConcurrencyBridge.hpp"
#include "../concurrency/Scheduler.hpp"
#include "../concurrency/WatcherRegistry.hpp"

#include <memory>
#include <cstdint>
#include <functional>

namespace havel::compiler {

/**
 * ExecutionEngine - Phase 3 Main Loop
 * 
 * Central coordinator for single-threaded cooperative goroutine execution.
 * 
 * Responsibilities:
 * 1. Main loop: executeFrame() - called repeatedly by event loop
 * 2. Scheduler integration - picks next runnable goroutine
 * 3. Event queue handling - drains callbacks before each frame
 * 4. Single-step execution - VM::executeOneStep()
 * 5. Result handling - manages goroutine state transitions
 * 
 * Non-blocking: All operations return immediately, no blocking waits.
 * 
 * CRITICAL INVARIANT: Single-threaded execution
 * - Only one goroutine runs at a time
 * - Main loop runs in application's event thread
 * - No locks needed in executeFrame()
 */
class ExecutionEngine {
public:
  ExecutionEngine(VM* vm, Scheduler* sched, EventQueue* eq);
  ~ExecutionEngine();

  // ========== MAIN LOOP ==========
  
  /**
   * executeFrame - Core Phase 3 main loop
   * 
   * Called repeatedly by application's event loop (e.g., 60x/second).
   * Executes one instruction in the next runnable goroutine, then returns.
   * 
   * Algorithm:
   * 1. Drain all pending callbacks (EventQueue::processAll)
   * 2. Pick next runnable goroutine (Scheduler::pickNext)
   * 3. If no work, return idle
   * 4. Execute one instruction (VM::executeOneStep)
   * 5. Handle result (YIELD/SUSPENDED/RETURNED/ERROR)
   * 
   * @return true if work remains, false if all goroutines suspended/done
   */
  bool executeFrame();
  
  /**
   * isDone - Check if all goroutines have completed
   * 
   * @return true if no runnable goroutines and no suspended goroutines
   */
  bool isDone() const;
  
  /**
   * shutdown - Gracefully shutdown execution
   */
  void shutdown();

  // ========== STATUS INSPECTION ==========
  
  /**
   * getStats - Get execution statistics
   */
  struct Stats {
    uint64_t frames_executed = 0;
    uint64_t goroutines_spawned = 0;
    uint64_t goroutines_completed = 0;
    uint64_t instructions_executed = 0;
  };
  Stats getStats() const { return stats_; }

  // ========== DEBUG ==========
  void setDebugMode(bool enabled) { debug_mode_ = enabled; }
  bool getDebugMode() const { return debug_mode_; }
  
  using DebugBreakCallback = std::function<void()>;
  void setDebugBreakCallback(DebugBreakCallback cb) { debug_break_cb_ = std::move(cb); }
  const DebugBreakCallback& getDebugBreakCallback() const { return debug_break_cb_; }
  
  
	WatcherRegistry* getWatcherRegistry() { return watcher_registry_.get(); }
	const WatcherRegistry* getWatcherRegistry() const { return watcher_registry_.get(); }

  void setConcurrencyBridge(ConcurrencyBridge* bridge) { concurrency_bridge_ = bridge; }
  ConcurrencyBridge* getConcurrencyBridge() const { return concurrency_bridge_; }

  EventQueue* getEventQueue() const { return event_queue_; }
  VM* getVM() const { return vm_; }
  Scheduler* getScheduler() const { return scheduler_; }

  void setScriptReady(bool ready) { script_ready_.store(ready, std::memory_order_release); }
  bool isScriptReady() const { return script_ready_.load(std::memory_order_acquire); }

  // Auto-reload: invoked when a FILE_READY event fires (the watched script
  // file changed). The engine owns the reload logic (re-compile, chunk
  // swap, __on_reload__); the handler is set after construction.
  using FileReadyCallback = std::function<void()>;
  void setFileReadyCallback(FileReadyCallback cb) { file_ready_cb_ = std::move(cb); }

  // Yield-period pump from the main VM dispatch loop. Drains pending
  // goroutines so a goroutine spawned inside a hotkey script gets a
  // chance to run while the main script fiber is blocking inside the
  // chunked sleep host function (runBytecodePipeline path).
  void processGoroutinesInline();

private:
  FileReadyCallback file_ready_cb_;
  // ========== CORE COMPONENTS ==========
  VM* vm_;                    // Bytecode virtual machine
  Scheduler* scheduler_;      // Goroutine scheduler
  EventQueue* event_queue_;   // Event callback queue
  ConcurrencyBridge* concurrency_bridge_ = nullptr;  
  
  
	std::unique_ptr<WatcherRegistry> watcher_registry_;

  // ========== STATE ==========
  bool running_ = false;
  std::atomic<bool> script_ready_{false};
  Stats stats_;
  bool debug_mode_ = false;
  DebugBreakCallback debug_break_cb_;
  bool inline_yield_active_ = false;
  std::unique_ptr<Fiber> main_script_fiber_;
  
  // ========== HELPER METHODS ==========
  void handleYield(Scheduler::Goroutine* g);
  void handleSuspended(Scheduler::Goroutine* g);
  // `result` is the goroutine's return value. It is published so a
  // goroutine parked on a join of this one can deliver it.
  void handleReturned(Scheduler::Goroutine* g, Value result = Value::makeNull());
  void handleError(Scheduler::Goroutine* g, const std::string& msg);

  // Publish a finished goroutine's result and wake its joiners.
  void publishGoroutineCompletion(Scheduler::Goroutine* g, Value result);


    void onThreadComplete(uint32_t thread_id);
    void onVariableChanged(const std::string& var_name);
    void onTimerFire(const TimerFirePayload& fire, bool is_timeout);
    void onChannelRecv(uint32_t channel_id);
    void onChannelSend(uint32_t channel_id);
  
  
  // Evaluates a condition bytecode for a specific watcher
  // Returns: condition result (true/false) on success, false if evaluation fails
  bool evaluateCondition(uint32_t watcher_id);
};

} // namespace havel::compiler
