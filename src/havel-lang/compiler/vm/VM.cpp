#include "VM.hpp"
#include "VMApi.hpp"
#include "VMInternals.hpp"
#ifdef HAVEL_ENABLE_CRANELIFT
#include "../core/CraneliftBackend.hpp"
#endif
#include "host/ServiceRegistry.hpp"
#include "../../../core/hotkey/HotkeyManager.hpp"
#include "../../../core/window/WindowManager.hpp"
#include "stdlib/HotkeyModule.hpp"
#include <iostream>

#if defined(__GNUC__) || defined(__clang__)
#define HAVE_COMPUTED_GOTO 1
#else
#define HAVE_COMPUTED_GOTO 0
#endif
#include "../../../utils/Logger.hpp"
#include "../../../utils/DebugFlags.hpp"
#include "../../runtime/Modules.hpp"
#include "../../runtime/concurrency/DependencyTracker.hpp"
#include "../../runtime/concurrency/Fiber.hpp"
#include "../../runtime/concurrency/Scheduler.hpp"
#include "../../runtime/concurrency/Thread.hpp"
#include "../../runtime/concurrency/WatcherRegistry.hpp"
#include "../../utils/ErrorPrinter.hpp"
#include "../runtime/EventQueue.hpp"
#include "../runtime/RuntimeSupport.hpp"
#include "c/ModulePlugin.h"
#include "compiler/vm/ModuleCompilerHook.hpp"
#include "dl/Loader.hpp"
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <unistd.h>

#include "../../stdlib/LogModule.hpp"
#include "havel-lang/compiler/runtime/DebugUtils.hpp"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <regex>
#include <set>
#include <sstream>
#include "../../runtime/ModuleLoader.hpp"

// Globals reconstructed per-process by host modules. Since host-fn fields
// serialize to null and these carry per-run state (app.args), they must never
// be baked into or restored from the .hvc cache.
static const std::unordered_set<std::string> &runtimeGlobalsSkipList() {
  static const std::unordered_set<std::string> names = {
      "app",
      "system",
      "scheduler",
      "load",
      "struct",
      "class",
      "prot",
      "fmt",
      "ffi",
      "fs",
      "bc",
      "shell",
      "sys",
      "time",
      "timer",
      "math",
      "rand",
      "random",
      "randint",
      "log",
      "jit",
      "debug",
      "readline",
      "browser",
      "http",
      "choice",
      "pack",
      "Regex",
      "Option",
      "Result",
      "getVariant",
      "state",
      // Host-namespace objects (contain host-fn fields that serialize to null).
      // Reconstructed per process, so a stale GLBS copy must not clobber them.
      "string",
      "String",
      "array",
      "Array",
      "bit",
      "ptr",
      "object",
      "Object",
      "physics",
      "Physics",
      "Type",
      "process",
      "wayland",
      "bytecodeBuilder",
  };
  return names;
}
#include <stdexcept>
#include <thread>

#include "../../stdlib/ShellModule.hpp"
#include "VMApi.hpp"
#include "core/config/ConfigManager.hpp"

#ifdef HAVEL_ENABLE_LLVM
#include "../BytecodeOrcJIT.h"
#endif

namespace havel::compiler {

// Sleep/wake instrumentation gate. Hoisted: these probes sit on hot paths
// (dispatch slow path, per-CALL suspension checks) and a per-call getenv
// measured at 3.5% of a closure-call benchmark profile.
namespace {
const bool g_sleep_trace = std::getenv("HAVEL_TRACE_SLEEP") != nullptr;
}

VM::VM() : VM(VMConfig{}) {}

VM::VM(const VMConfig &cfg) {
  // Heap owner-thread fast path: constructed here, re-asserted on every
  // dispatch loop entry (same thread in practice; idempotent store).
  heap_.setOwnerThread();
  vm_config_ = cfg;
  tiering_enabled_ = cfg.tiering_enabled || envU64("HAVEL_TIERING", 0) != 0;
  tier2_threshold_ =
      cfg.tier2_threshold > 0 ? cfg.tier2_threshold : envU64("HAVEL_TIER2_THRESHOLD", 10000);
  tier2_flush_on_shutdown_ = cfg.tier2_flush_on_shutdown || envU64("HAVEL_TIER2_FLUSH", 0) != 0;
  max_call_depth_ = cfg.max_call_depth;
  max_instructions_ = cfg.max_instructions;
  heap_.setAllocationBudget(cfg.gc_budget);
  heap_.setHeapMaxBytes(cfg.heap_max_bytes);
  heap_.setStopTheWorldMode(cfg.gc_stop_the_world);
  heap_.setFullCollectionInterval(cfg.gc_full_collection_interval);
  heap_.setPromotionAgeThreshold(cfg.gc_promotion_age);
  heap_.setAllocationCounter(profiler_.allocationSink());
  // A timer whose handle the script drops is collected by the sweep, which
  // reports it here so the closure pin dies with it. Without this the pin
  // outlives the timer: a script that toggles a timer by nulling the global
  // instead of calling stop() leaks one external root per toggle, and every
  // GC cycle then marks all of them - progressive scheduler slowdown.
  heap_.addIntervalFreedHook([this](uint32_t id) { releaseIntervalClosure(id); });
  heap_.addTimeoutFreedHook([this](uint32_t id) { releaseTimeoutClosure(id); });
  timer_check_interval_ = cfg.timer_check_interval;
  if (!cfg.self_hosted_modules_path.empty()) {
    self_hosted_modules_path_ = cfg.self_hosted_modules_path;
    // Add self-hosted modules subdirectories to search paths for hierarchical module resolution
    moduleLoader_.addSearchPath(cfg.self_hosted_modules_path + "/modules/lang");
    moduleLoader_.addSearchPath(cfg.self_hosted_modules_path + "/modules/std");
    moduleLoader_.addSearchPath(cfg.self_hosted_modules_path + "/modules/app");
    moduleLoader_.addSearchPath(cfg.self_hosted_modules_path + "/modules");
  }
  registerDefaultHostFunctions();

#if defined(HAVEL_ENABLE_LLVM) || defined(HAVEL_ENABLE_CRANELIFT)
  if (tiering_enabled_) {
    // Tiered execution (TODO #25): tier 1 goes to the fast backend when one
    // is compiled in (Cranelift prototype, ENABLE_CRANELIFT), tier 2 to the
    // optimizing ORC JIT. Without a fast backend the composite degrades to
    // ORC for both tiers; without LLVM the ORC tier is absent and both
    // tiers run through the fast backend.
    std::unique_ptr<CompilerBackend> optimizing;
#ifdef HAVEL_ENABLE_LLVM
    optimizing = std::make_unique<JITCompilerBackend>(std::make_unique<BytecodeOrcJIT>());
#endif
    std::unique_ptr<CompilerBackend> fast;
#if defined(HAVEL_ENABLE_CRANELIFT)
    {
      auto cranelift = std::make_unique<CraneliftBackend>();
      if (cranelift->available()) {
        fast = std::move(cranelift);
      }
      // Unavailable (staticlib failed to initialize) leaves fast null;
      // TieredBackend then routes both tiers through ORC.
    }
#endif
    backend_ = std::make_unique<TieredBackend>(std::move(fast), std::move(optimizing));
    backend_->set_debug_mode(cfg.debugJIT);
  }
#endif
}

VM::VM(const ::havel::HostContext &ctx) : VM(ctx, VMConfig{}) {}

VM::VM(const ::havel::HostContext &ctx, const VMConfig &cfg) {
  vm_config_ = cfg;
  tiering_enabled_ = cfg.tiering_enabled || envU64("HAVEL_TIERING", 0) != 0;
  tier1_threshold_ =
      cfg.tier1_threshold > 0 ? cfg.tier1_threshold : envU64("HAVEL_TIER1_THRESHOLD", 1000);
  tier2_threshold_ =
      cfg.tier2_threshold > 0 ? cfg.tier2_threshold : envU64("HAVEL_TIER2_THRESHOLD", 10000);
  tier2_flush_on_shutdown_ = cfg.tier2_flush_on_shutdown || envU64("HAVEL_TIER2_FLUSH", 0) != 0;
  context_ = &ctx;
  max_call_depth_ = cfg.max_call_depth;
  max_instructions_ = cfg.max_instructions;
  heap_.setAllocationBudget(cfg.gc_budget);
  heap_.setHeapMaxBytes(cfg.heap_max_bytes);
  heap_.setStopTheWorldMode(cfg.gc_stop_the_world);
  heap_.setFullCollectionInterval(cfg.gc_full_collection_interval);
  heap_.setPromotionAgeThreshold(cfg.gc_promotion_age);
  heap_.setAllocationCounter(profiler_.allocationSink());
  // A timer whose handle the script drops is collected by the sweep, which
  // reports it here so the closure pin dies with it. Without this the pin
  // outlives the timer: a script that toggles a timer by nulling the global
  // instead of calling stop() leaks one external root per toggle, and every
  // GC cycle then marks all of them - progressive scheduler slowdown.
  heap_.addIntervalFreedHook([this](uint32_t id) { releaseIntervalClosure(id); });
  heap_.addTimeoutFreedHook([this](uint32_t id) { releaseTimeoutClosure(id); });
  timer_check_interval_ = cfg.timer_check_interval;
  if (!cfg.self_hosted_modules_path.empty()) {
    self_hosted_modules_path_ = cfg.self_hosted_modules_path;
  }
  registerDefaultHostFunctions();

#if defined(HAVEL_ENABLE_LLVM) || defined(HAVEL_ENABLE_CRANELIFT)
  if (tiering_enabled_) {
    // Tiered execution (TODO #25): tier 1 goes to the fast backend when one
    // is compiled in (Cranelift prototype, ENABLE_CRANELIFT), tier 2 to the
    // optimizing ORC JIT. Without a fast backend the composite degrades to
    // ORC for both tiers; without LLVM the ORC tier is absent and both
    // tiers run through the fast backend.
    std::unique_ptr<CompilerBackend> optimizing;
#ifdef HAVEL_ENABLE_LLVM
    optimizing = std::make_unique<JITCompilerBackend>(std::make_unique<BytecodeOrcJIT>());
#endif
    std::unique_ptr<CompilerBackend> fast;
#if defined(HAVEL_ENABLE_CRANELIFT)
    {
      auto cranelift = std::make_unique<CraneliftBackend>();
      if (cranelift->available()) {
        fast = std::move(cranelift);
      }
      // Unavailable (staticlib failed to initialize) leaves fast null;
      // TieredBackend then routes both tiers through ORC.
    }
#endif
    backend_ = std::make_unique<TieredBackend>(std::move(fast), std::move(optimizing));
    backend_->set_debug_mode(cfg.debugJIT);
  }
#endif
}

void VM::setMaxCallDepth(size_t value) {
  max_call_depth_ = value;
}

std::shared_ptr<BytecodeChunk> VM::findOwningChunk(const BytecodeChunk *raw) const {
  if (!raw)
    return nullptr;
  if (main_chunk_.get() == raw)
    return main_chunk_;
  for (const auto &pc : persistent_chunks_) {
    if (pc.get() == raw)
      return pc;
  }
  for (const auto &[_, mc] : module_chunks_) {
    (void)_;
    if (mc.get() == raw)
      return mc;
  }
  for (const auto &rc : repl_chunks_) {
    if (rc.get() == raw)
      return rc;
  }
  return nullptr;
}

Value VM::pinCallableAsClosure(Value callable) {
  if (callable.isClosureId())
    return callable;
  if (!callable.isFunctionObjId())
    return Value::makeNull();

  uint32_t function_index = callable.asFunctionObjId();
  const BytecodeChunk *chunk = current_chunk;
  std::shared_ptr<BytecodeChunk> chunk_ref = findOwningChunk(current_chunk);

  auto try_chunk = [&](const std::shared_ptr<BytecodeChunk> &candidate) {
    if (candidate && candidate->getFunction(function_index)) {
      chunk = candidate.get();
      chunk_ref = candidate;
    }
  };
  if (!chunk || !chunk->getFunction(function_index))
    try_chunk(main_chunk_);
  if (!chunk || !chunk->getFunction(function_index)) {
    for (auto &pc : persistent_chunks_)
      try_chunk(pc);
  }
  if (!chunk || !chunk->getFunction(function_index)) {
    for (auto &[_, mc] : module_chunks_)
      try_chunk(mc);
  }

  if (chunk && chunk->getFunction(function_index)) {
    auto ref = heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = function_index,
                                                            .chunk_index = 0,
                                                            .chunk = chunk,
                                                            .chunk_ref = std::move(chunk_ref),
                                                            .module_globals = nullptr,
                                                            .upvalues = {}});
    return Value::makeClosureId(ref.id);
  }
  return Value::makeNull();
}

// Close open upvalue cells captured by a closure about to be spawned as a
// goroutine. Open cells reference the spawning frame's locals region
// (locals_base + open_index into the shared VM locals array); the goroutine
// runs with its own cleared locals, so those indices would read the
// goroutine's locals instead of the captured values. Closing captures the
// current value; the cell object stays shared, so sibling closures (and
// STORE_UPVALUE from any side) still observe the same cell.
void VM::closeOpenUpvaluesForSpawn(uint32_t closure_id) {
  auto *closure = heap_.closure(closure_id);
  if (!closure)
    return;

  for (auto &cell : closure->upvalues) {
    if (!cell)
      continue;
    if (!cell->is_open)
      continue;
    // Read the value the open cell currently aliases. The cell's
    // locals_base/open_index refer to the shared locals array as laid out
    // by the spawning frame — still valid right now, at spawn time.
    uint32_t abs_index = cell->locals_base + cell->open_index;
    Value current = (abs_index < locals.size()) ? locals[abs_index] : Value::makeNull();
    cell->close(current);
  }
}

VM::~VM() {
  // Subsystems with threads that call back into the VM (notably the Qt idle
  // timer) unregister before any VM state becomes invalid.
  for (auto &callback : shutdown_callbacks_) {
    callback();
  }
  shutdown_callbacks_.clear();

  // Stop the timer threads BEFORE anything else. Their callbacks read
  // the event queue pointer (which the owner may already have released)
  // and push into it; a timer still ticking when the VM - or the queue's
  // owner - goes away reads freed memory. The timer threads capture
  // `this`, so they must not outlive the VM.
  heap_.stopAllIntervals();
  heap_.stopAllTimeouts();

  // Safety net for embedders that never call flushTier2Queue() from their own
  // shutdown path. HavelEngine::shutdown() flushes while the JIT is still
  // attached; from here the backend is normally already released, so this
  // runs the same progress-bounded loop and exits immediately.
  flushTier2Queue();
  if (tiering_enabled_) {
    ::havel::info("[tiering] transitions: tier1={} tier1_refused={} tier2_enqueued={} "
                  "tier2_compiled={} tier2_dup_skipped={}",
                  tier1_transition_count_.load(), tier1_refused_count_.load(),
                  tier2_enqueue_count_.load(), tier2_compile_count_.load(),
                  tier2_skip_duplicate_count_.load());
    // Self-declaration: a tiered run that never tiers is an interpreter
    // run wearing the flag. Every log now either says the JIT ran or
    // says it did not - no silent interpreter-only "passes" of
    // tiering-flagged tests (see scripts/ci/jit-parity-test.sh, which
    // turns this line into a hard gate failure).
    if (tier1_transition_count_.load() == 0) {
      ::havel::warning("[tiering] WARN: --tiering was set but no function reached "
                       "tier1; the JIT was not exercised (no backend built in, or "
                       "nothing crossed the threshold)");
    }
  }
  // Runtime profiling summary (TODO #26): one line at shutdown so the
  // basic counters are observable in every run.
  ::havel::info("[profiler] {}", profiler_.summary());
  for (auto &[name, rootId] : host_function_gc_roots_) {
    unpinExternalRoot(rootId);
  }
  host_function_gc_roots_.clear();
  for (auto &[name, rootId] : module_cache_gc_roots_) {
    unpinExternalRoot(rootId);
  }
  module_cache_gc_roots_.clear();
  for (uint64_t rootId : tracked_external_roots_) {
    unpinExternalRoot(rootId);
  }
  tracked_external_roots_.clear();
  // Callback pins are external roots too (registerCallback returns the root
  // id as the CallbackId). A binding still live at shutdown - a hotkey
  // action/condition closure, an event-listener callback - kept its pin
  // otherwise, and the "N external roots still pinned" warning fired with
  // one root per live binding (263 for a 130-hotkey config).
  for (CallbackId cbId : callback_root_ids_) {
    unpinExternalRoot(cbId);
  }
  callback_root_ids_.clear();
  imported_module_globals_.clear();

  if (heap_.externalRootCount() > 0) {
    ::havel::warning("[VM][GC] {} external roots still pinned at VM shutdown",
                     heap_.externalRootCount());
    heap_.forEachExternalRoot([this](uint64_t id, const Value &v) {
      // Value's tag is private state (Value.hpp:154) with no accessor, so
      // the shutdown warning reports the rendered value rather than a
      // numeric tag - the old code referenced a member Value never had.
      bool inHostFn = false;
      for (const auto &[name, rid] : host_function_gc_roots_)
        if (rid == id) inHostFn = true;
      ::havel::warning("[VM][GC] leaked external root id={} value={} ref={} "
                       "inHostFnMap={} inCallbackSet={} inTracked={}",
                       id, toString(v),
                       v.isClosureId() ? v.asClosureId()
                                       : (v.isFunctionObjId() ? v.asFunctionObjId() : 0),
                       inHostFn, callback_root_ids_.count(id) != 0,
                       std::find(tracked_external_roots_.begin(),
                                 tracked_external_roots_.end(), id) !=
                           tracked_external_roots_.end());
    });
  }

  module_chunks_.clear();
  repl_chunks_.clear();
  persistent_chunks_.clear();
  backedge_counters_.clear();
  tier1_compiled_.clear();
  tier2_compiled_.clear();
  tier2_backedge_sites_.clear();
  protocol_contracts_.clear();
  protocol_impls_.clear();
  type_protocols_.clear();
  overloaded_methods_.clear();
  function_properties_.clear();
  closure_properties_.clear();
  hostfunc_properties_.clear();
  direct_call_thunks_.clear();
  coroutine_to_frame_.clear();
  globals_stack_.clear();
  thread_results_.clear();
  timeout_results_.clear();
  interval_results_.clear();
}

template <typename T> T VM::getValue(const Value &value) {
  if constexpr (std::is_same_v<T, std::nullptr_t>) {
    return nullptr;
  } else if constexpr (std::is_same_v<T, bool>) {
    return value.asBool();
  } else if constexpr (std::is_same_v<T, int64_t>) {
    return value.asInt();
  } else if constexpr (std::is_same_v<T, double>) {
    return value.asDouble();
  } else if constexpr (std::is_same_v<T, std::string>) {
    // TODO: string pool lookup
    return "<string:" + std::to_string(value.asStringValId()) + ">";
  }

  COMPILER_THROW("Invalid type conversion");
}

const VM::CallFrame &VM::currentFrame() const {
  if (frame_count_ == 0) {
    COMPILER_THROW("No active call frame");
  }
  return frame_arena_[frame_count_ - 1];
}

VM::CallFrame &VM::currentFrame() {
  if (frame_count_ == 0) {
    COMPILER_THROW("No active call frame");
  }
  return frame_arena_[frame_count_ - 1];
}

Value VM::getConstant(uint32_t index) {
  auto &consts = currentFrame().function->constants;
  if (index >= consts.size()) {
    return Value::makeNull();
  }
  return consts[index];
}

VM::ExecutionState VM::saveState() const {
  ExecutionState state;
  state.stack = stack;
  state.locals = locals;
  state.frames = frame_arena_;
  state.frame_count = frame_count_;
  return state;
}

void VM::restoreState(const ExecutionState &state) {
  stack = state.stack;
  locals = state.locals;
  immutable_locals_.clear(); // stale indices from old locals
  frame_arena_ = state.frames;
  frame_count_ = state.frame_count;
}

void VM::scheduleCall(const Value &fn, const std::vector<Value> &args, Value &result,
                      bool &completed) {
  std::lock_guard<std::mutex> lock(pending_calls_mutex_);
  pending_calls.push_back({fn, args, &result, &completed});
  // Note: notify not needed since processPendingCalls is called from dispatch
  // loop
}

void VM::processPendingCalls() {
  std::vector<PendingCall> calls_to_process;
  {
    std::lock_guard<std::mutex> lock(pending_calls_mutex_);
    calls_to_process = std::move(pending_calls);
    pending_calls.clear();
  }

  // Process all pending calls - just doCall, let outer loop execute
  for (auto &call : calls_to_process) {
    doCall(call.fn, call.args);
    if (call.completed) {
      *call.completed = true;
    }
  }
}

// Synchronous call for host functions - executes callback and returns result
// Uses full state save/restore to avoid nested dispatch loop corruption
Value VM::callFunctionSync(const Value &fn, const std::vector<Value> &args) {
  // Save complete VM execution state
  auto saved_stack = stack;
  auto saved_locals = locals;
  auto saved_frame_arena = frame_arena_;
  size_t saved_frame_count = frame_count_;
  const BytecodeChunk *saved_chunk = current_chunk;
  auto saved_open_upvalues = open_upvalues;
  bool saved_exception = has_current_exception_;
  Value saved_exception_val = current_exception_;
  size_t saved_gc_suspend = gc_suspend_counter_;

  const BytecodeChunk *outer_chunk = current_chunk;
  if (!current_chunk && main_chunk_) {
    current_chunk = main_chunk_.get();
  }

  // Execute the call
  doCall(fn, args);
  // Same tick-budget hazard as VM::call (see the comment there): a host
  // function's synchronous re-entry is not a time-slice point. With the
  // goroutine tick budget still armed, an early return here leaves the
  // callee's frame live; the result read below pops a mid-frame operand,
  // and the state restores below discard the half-executed frame.
  // Disarm for the nested loop; the outer armed loop still expires at
  // its next checkpoint (the global dispatch counter keeps counting).
  const uint64_t sync_saved_tick_budget = fast_tick_budget_;
  fast_tick_budget_ = 0;
  runDispatchLoop(saved_frame_count);
  fast_tick_budget_ = sync_saved_tick_budget;

  // Get result from stack top BEFORE restoring state
  Value result;
  if (!stack.empty()) {
    result = stack.back();
    stack.pop_back();
  }

  // Restore all VM state. locals is the critical one: the callee's
  // region (>= saved_locals.size(), grown by doCall) is discarded, but
  // the CALLER region below it must reflect writes made DURING the call.
  // The callee's open upvalues can point INTO the caller's region
  // (nested closures like the self-hosted parser's advance() capturing
  // pos), and STORE_UPVALUE writes land there via
  // havel_vm_upvalue_set / interpreter upvalue stores. Restoring the
  // pre-call snapshot wiped those writes: a JIT-compiled
  // skipCommentsAndNewlines looping over havel_vm_call ->
  // callFunctionSync(advance) saw pos revert to its pre-call value
  // every iteration and never terminated.
  stack = std::move(saved_stack);
  locals.resize(saved_locals.size());
  immutable_locals_.clear();
  frame_count_ = saved_frame_count;
  current_chunk = outer_chunk;
  open_upvalues = std::move(saved_open_upvalues);
  has_current_exception_ = saved_exception;
  current_exception_ = saved_exception_val;
  gc_suspend_counter_ = saved_gc_suspend;

  return result;
}

Value VM::execute(const BytecodeChunk &chunk, const std::string &function_name,
                  const std::vector<Value> &args) {
  const BytecodeChunk *saved_chunk = current_chunk;
  current_chunk = &chunk;

  const auto *entry = chunk.getFunction(function_name);
  if (!entry) {
    COMPILER_THROW("Function not found: " + function_name);
  }

  while (!stack.empty()) {
    stack.pop_back();
  }
  locals.clear();
  frame_count_ = 0;

  if (gc_suspend_counter_ == 0)
    collectGarbage();

  open_upvalues.clear();
  has_current_exception_ = false;
  current_exception_ = nullptr;
  registerDefaultHostGlobals();
  host_globals_registered_ = true;
  // Copy host function globals to globals map so LOAD_GLOBAL finds them
  for (const auto &[name, value] : host_function_globals_) {
    globals[name] = value;
  }
  if (post_reset_setup_) {
    post_reset_setup_(*this);
  }
  opcode_counts_.fill(0);
  // executed_instructions_ is NOT reset here: it counts the work against
  // the VM's instruction budget, which bounds the VM's TOTAL work. A
  // script that reaches execute() more than once (eval(), a module load,
  // a re-entrant host call) would otherwise clear the count and let an
  // unbounded loop escape the budget. setMaxInstructions() starts a fresh
  // count when a new limit is set.

  if (frame_arena_.size() <= frame_count_) {
    frame_arena_.push_back(CallFrame{entry, &chunk, 0, 0, 0, false, {}, {}, 0, {}});
  } else {
    frame_arena_[frame_count_] = CallFrame{entry, &chunk, 0, 0, 0, false, {}, {}, 0, {}};
  }
  frame_count_++;
  locals.resize(entry->local_count);

  // Lifecycle hook: `on start { }` runs once at script load, before the
  // entry function. Compiled as __on_start__; callFunctionSync saves and
  // restores this frame, so the entry frame below is untouched.
  if (function_name != "__on_start__") {
    if (const auto *onStartFn = chunk.getFunction("__on_start__")) {
      callFunctionSync(Value::makeFunctionObjId(chunk.getFunctionIndex(onStartFn)), {});
      current_chunk = &chunk;
    } else {
    }
  }

  if (!args.empty()) {
    if (entry->variadic_param_index != UINT32_MAX) {
      // Variadic function: allow >= variadic_param_index args
      if (args.size() < entry->variadic_param_index) {
        COMPILER_THROW("Argument count mismatch for entry function '" + function_name +
                       "' (expected at least " + std::to_string(entry->variadic_param_index) +
                       ", got " + std::to_string(args.size()) + ")");
      }
      // Copy fixed params
      for (uint32_t i = 0; i < entry->variadic_param_index; ++i) {
        if (i < args.size()) {
          locals[i] = args[i];
        }
      }
      // Pack remaining args into array at variadic_param_index
      auto arrRef = heap_.allocateArray();
      auto *arr = heap_.array(arrRef.id);
      for (size_t i = entry->variadic_param_index; i < args.size(); ++i) {
        arr->push_back(std::move(args[i]));
      }
      locals[entry->variadic_param_index] = Value::makeArrayId(arrRef.id);
    } else {
      // Non-variadic: exact match required
      if (args.size() != entry->param_count) {
        COMPILER_THROW("Argument count mismatch for entry function '" + function_name +
                       "' (expected " + std::to_string(entry->param_count) + ", got " +
                       std::to_string(args.size()) + ")");
      }
      for (uint32_t i = 0; i < entry->param_count; ++i) {
        locals[i] = args[i];
      }
    }
  }

  if (debug_mode) {
    ::havel::debug("=== Executing function: {} ===", function_name);
  }
  // Same as executePersistent: a fresh pipeline call does not resume into
  // the previous dispatch's suspension record. Drivers (REPL pump, IO
  // thread slices) leave the flag behind; the ops would bail otherwise.
  clearLastSuspension();

  // If a scheduler is available, run the main script as a goroutine
  // so it cooperatively yields with other goroutines (spawned via go/async).
  // This avoids the main script starving goroutines when running in the
  // fast dispatch path which never calls yield_callback.
  if (scheduler_) {
    vm_in_execute_.store(true, std::memory_order_release);
    uint32_t entry_index = chunk.getFunctionIndex(entry);
    auto *g = new Scheduler::Goroutine(scheduler_->nextGoroutineId(), "main-script",
                                       FiberPriority::NORMAL);
    main_script_goroutine_id_ = g->id;
    // The entry must carry its chunk: a persistent callback may run first
    // and change current_chunk before this main script is picked. A bare
    // FunctionObjId would then resolve the new script against the old chunk.
    g->callable = pinCallableAsClosure(Value::makeFunctionObjId(entry_index));
    g->function_id = entry_index;
    g->state = Scheduler::GoroutineState::Created;
    g->fiber = new Fiber(g->id, entry_index, 0, "main-script");
    scheduler_->registerGoroutine(g);
    scheduler_->enqueue(g);

    // Run scheduler loop until main script completes
    while (main_script_goroutine_id_ != UINT32_MAX) {
      // Cooperative exit: a goroutine (or hotkey) may have called exit()
      // while the main script is suspended in sleep/await. Without this
      // check the main goroutine re-suspends forever and the VM never
      // unwinds; the EventLoop's quitEventLoop() cannot help because the
      // main thread is here, not inside runEventLoop(). Break so
      // vm->execute() returns and the launcher reports exit_code_.
      if (exit_requested_.load())
        break;
      // Drain the event queue so TIMER_FIRE (and HOTKEY_FIRE, CHANNEL_RECV,
      // etc.) are dispatched to their handlers.  The timer thread pushes
      // TIMER_FIRE events; ExecutionEngine's handler schedules them as
      // goroutines via the scheduler.  Without this, events pile up in the
      // queue and timeout{} / interval{} blocks never fire.
      if (event_queue_)
        event_queue_->processAll();
      scheduler_->wakeSleepingGoroutines();
      // Also drain timer callbacks pushed via VM::setEventQueue's handler
      // (used when ExecutionEngine is not active, e.g. direct VM usage).
      executePendingTimerCallbacks();
      auto *cur = scheduler_->pickNext();
      if (!cur) {
        size_t sc = scheduler_->suspendedCount();
        if (sc == 0)
          break;
        // A goroutine sleeping with a deadline will wake on its own —
        // the deadline poll below handles it. Only decide "script done"
        // when nothing sleeps and nothing awaits an event-driven resume.
        auto deadline = scheduler_->nextSleepDeadline();
        if (!deadline) {
          // Persistent goroutines (hotkey/update) park forever by design;
          // when they are all that remains, the script is done. Otherwise
          // (async host call, channel wait, thread join) keep pumping.
          if (scheduler_->suspendedAwaitingResume() == 0)
            break;
        }
        if (::getenv("HAVEL_TRACE_SCHED_STALL")) {
          // Only log when this null-stall actually persists: the pickNext-null
          // state is a *normal* transient whenever two goroutines are asleep at
          // once (the usual dual sleep+main pattern). Rate-limit to once per
          // wall-clock second, AND gate on a genuine lost-wakeup shape
          // (hasStallIndicator: overdue sleeper or parked-with-no-wait-target)
          // so healthy runs - including fully-idle hotkey daemons parked in
          // HotkeyWait by design - stay quiet.
          static time_t s_last_stall_log = 0;
          time_t now_sec = ::time(nullptr);
          if (now_sec != s_last_stall_log && scheduler_->hasStallIndicator()) {
            s_last_stall_log = now_sec;
            scheduler_->dumpGoroutineStates("pickNext-null stall");
          }
        }
        if (!deadline) {
          // Suspended goroutines await event-driven resume (async host
          // call on a worker, channel, thread join) — no sleep deadline.
          // Wait on the deferred-wakeup fd so the resume jolts the
          // loop; exit_requested_ at the loop top still honors exit.
          // If only persistent hotkey goroutines remain, the script is
          // done (checked above before the stall log).
          int wakeupFd = scheduler_->deferredWakeupFd();
          if (wakeupFd >= 0) {
            struct pollfd pfd;
            pfd.fd = wakeupFd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = ::poll(&pfd, 1, 100);
            if (pr > 0 && (pfd.revents & POLLIN)) {
              uint64_t val;
              while (::read(wakeupFd, &val, sizeof(val)) == sizeof(val)) {
              }
            }
          } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
          continue;
        }
        auto now = std::chrono::steady_clock::now();
        if (*deadline <= now)
          continue;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
        auto sleepMs = std::min(ms, 100L);
        // Wait on the scheduler's deferred-wakeup fd so that hotkey
        // triggers (or any notifyWakeup()) arriving on the IO thread
        // break this sleep immediately instead of stalling for the full
        // sleepMs. Without this poll(), the main VM scheduler loop sits
        // in sleep_for(100ms) while the hotkey goroutine sits in the
        // HOTKEY queue. pickNext() would prefer it, but we never get to
        // pickNext until the sleep expires. Result: ~100ms latency from
        // physical key event to hotkey block entry, every time. By
        // waiting on the fd here, notifyWakeup() (called by requeueFront
        // when wakeHotkey fires) jolt us awake so the next iteration's
        // pickNext() pops the hotkey goroutine promptly.
        int wakeupFd = scheduler_->deferredWakeupFd();
        if (wakeupFd >= 0) {
          struct pollfd pfd;
          pfd.fd = wakeupFd;
          pfd.events = POLLIN;
          pfd.revents = 0;
          int pr = ::poll(&pfd, 1, static_cast<int>(sleepMs));
          if (pr > 0 && (pfd.revents & POLLIN)) {
            // Drain coalesced wakeups so the next poll doesn't return
            // immediately with stale data.
            uint64_t val;
            while (::read(wakeupFd, &val, sizeof(val)) == sizeof(val)) {
            }
          }
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
        continue;
      }
      scheduler_->setCurrent(cur);
      // Conditional hotkey: re-check the condition on every trigger, then
      // re-park if false so its body never runs for this press.
      if (!hotkeyConditionAllows(cur)) {
        continue;
      }
      if (cur->state == Scheduler::GoroutineState::Created) {
        auto result = startGoroutineCall(cur->callable, cur->locals);
        if (result != VM::GoroutineCallResult::Failed) {
          cur->state = Scheduler::GoroutineState::Runnable;
          current_executing_fiber_ = cur->fiber;
          runDispatchLoop(0);
          current_executing_fiber_ = nullptr;
        } else {
          cur->state = Scheduler::GoroutineState::Done;
          if (cur->id == main_script_goroutine_id_) {
            main_script_goroutine_id_ = UINT32_MAX;
          }
        }
      } else if (cur->state == Scheduler::GoroutineState::Runnable ||
                 cur->state == Scheduler::GoroutineState::Running) {
        if (cur->fiber) {
          loadFiberState(cur->fiber);
          // Resumed from a parked wait (async host call, channel):
          // swap the Pending placeholder for the delivered result.
          // Mirrors the HavelEngine resume path.
          {
            std::lock_guard wlock(cur->wait_handle_mutex_);
            if (cur->wait_handle.awaiting_event()) {
              deliverResumeValue(cur->wait_handle.type, cur->wait_handle.resume_value,
                                 cur->wait_handle.target_id, cur->channel_iter_pending);
              cur->wait_handle.clear();
              cur->channel_iter_pending = false;
            }
          }
          current_executing_fiber_ = cur->fiber;
          runDispatchLoop(0);
          current_executing_fiber_ = nullptr;
        }
      }
      uint8_t lastReason = getLastSuspensionReason();
      void *lastContext = getLastSuspensionContext();
      if (lastReason != 0) {
        clearLastSuspension();
        if (cur->fiber)
          saveFiberState(cur->fiber);
        using F = SuspensionReason;
        using S = Scheduler::SuspensionReason;
        S schedReason = S::None;
        switch (static_cast<F>(lastReason)) {
        case F::SLEEP:
          schedReason = S::SleepWait;
          break;
        case F::CHANNEL_RECV:
          schedReason = S::ChannelWait;
          break;
        case F::CHANNEL_SEND:
          schedReason = S::ChannelSendWait;
          break;
        case F::THREAD_JOIN:
          schedReason = S::ThreadWait;
          break;
        case F::TIMER:
          schedReason = S::TimerWait;
          break;
        case F::HOTKEY_WAIT:
          schedReason = S::HotkeyWait;
          break;
        case F::COROUTINE_WAIT:
          schedReason = S::CoroutineWait;
          break;
        // AWAIT/EXTERNAL: fiber-suspending host call or general await.
        // No dedicated Scheduler reason; wait_handle (EXTERNAL+token)
        // is the authoritative resume key. None is correct.
        case F::AWAIT:
        case F::EXTERNAL:
          schedReason = S::None;
          break;
        default:
          break;
        }
        cur->state = Scheduler::GoroutineState::Suspended;
        cur->suspension_reason.store(schedReason, std::memory_order_release);
        if (cur->fiber) {
          cur->fiber->state = FiberState::SUSPENDED;
          cur->fiber->suspended_reason = static_cast<F>(lastReason);
        }
        if (static_cast<F>(lastReason) == F::SLEEP) {
          auto ms = reinterpret_cast<intptr_t>(lastContext);
          std::lock_guard wlock(cur->wait_handle_mutex_);
          cur->wait_handle.type = Scheduler::AwaitableType::SLEEP;
          cur->wait_handle.deadline =
              std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        }
        // Record WHAT the goroutine is waiting for, not just that it is
        // waiting. The wait_handle is the resume key: the completion path
        // finds a joiner by matching wait_handle.target_id against the id
        // of the goroutine that finished. Without this the waiter's
        // wait_handle stayed NONE, no completion could ever match it, and
        // the joiner stayed suspended forever.
        //
        // Mirrors the equivalent block in ExecutionEngine::processGoroutinesInline.
        {
          std::lock_guard wlock(cur->wait_handle_mutex_);
          switch (static_cast<F>(lastReason)) {
          case F::THREAD_JOIN: {
            uint32_t tid = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            cur->wait_handle.type = Scheduler::AwaitableType::THREAD_JOIN;
            cur->wait_handle.target_id = tid;
            break;
          }
          case F::CHANNEL_RECV: {
            uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            cur->wait_handle.type = Scheduler::AwaitableType::CHANNEL_RECV;
            cur->wait_handle.target_id = ch_id;
            break;
          }
          case F::CHANNEL_SEND: {
            uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            cur->wait_handle.type = Scheduler::AwaitableType::CHANNEL_SEND;
            cur->wait_handle.target_id = ch_id;
            break;
          }
          case F::COROUTINE_WAIT: {
            uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            cur->wait_handle.type = Scheduler::AwaitableType::COROUTINE;
            cur->wait_handle.target_id = co_id;
            break;
          }
          case F::TIMER: {
            uint32_t timer_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            cur->wait_handle.type = Scheduler::AwaitableType::TIMER_WAIT;
            cur->wait_handle.target_id = timer_id;
            break;
          }
          default:
            break;
          }
        }
        if (scheduler_->current() == cur)
          scheduler_->clearCurrent();
      } else if (cur->update_interval_ms > 0) {
        scheduler_->clearCurrent();
        cur->ip = 0;
        cur->stack.clear();
        cur->locals.clear();
        auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(cur->update_interval_ms);
        {
          std::lock_guard wlock(cur->wait_handle_mutex_);
          cur->wait_handle.type = Scheduler::AwaitableType::SLEEP;
          cur->wait_handle.deadline = deadline;
        }
        cur->state = Scheduler::GoroutineState::Suspended;
        cur->suspension_reason.store(Scheduler::SuspensionReason::SleepWait,
                                     std::memory_order_release);
      } else if (cur->persistent) {
        cur->state = Scheduler::GoroutineState::Suspended;
        cur->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
        if (cur->fiber) {
          cur->fiber->state = FiberState::SUSPENDED;
          cur->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
        }
        if (scheduler_->current() == cur)
          scheduler_->clearCurrent();
      } else {
        cur->state = Scheduler::GoroutineState::Done;
        if (cur->fiber)
          cur->fiber->state = FiberState::DONE;
        // Publish the result and wake anyone parked on a join of this
        // goroutine. execute() drives goroutines through this path, not
        // ExecutionEngine::handleReturned, so without this a joiner stayed
        // suspended forever.
        //
        // The goroutine's return value is the top of the VM operand stack:
        // doReturn() pops it there and nothing else consumes it before this
        // point.
        {
          Value result = stack.empty() ? Value::makeNull() : stack.back();
          scheduler_->publishCompletion(cur, result);
        }
        // Main script completed: unwound the execute() scheduler loop here
        // instead of idling below. Live goroutines the script left behind
        // (timers, worker loops, hotkey handlers) are exactly the things a
        // caller keeps pumping after execute() returns — the REPL's pump
        // callback (io->PumpOnce + tickScheduler), the script-mode tick
        // loop, the daemon idle callback. Before this, a script whose main
        // returned while a sleeping goroutine was still alive kept the loop
        // alive forever: nextSleepDeadline() always produced a near-future
        // deadline, so neither break fired and `havel --repl script.hv`
        // never reached "Enter REPL..." (repl+script wedged after the
        // script ran; same wedge in script-only strategies).
        if (cur->id == main_script_goroutine_id_) {
          main_script_goroutine_id_ = UINT32_MAX;
        }
      }
    }
    vm_in_execute_.store(false, std::memory_order_release);
  } else {
    // No scheduler: run the plain dispatch loop directly (same contract
    // executePersistent uses below). Before this, execute() silently
    // skipped execution and returned null whenever no scheduler was
    // installed (C API havel_loadstring, direct VM usage) — the setup ran
    // but no dispatch loop ever consumed the bytecode.
    runDispatchLoop(0);
  }

  // Clean up
  main_script_goroutine_id_ = UINT32_MAX;

  current_chunk = saved_chunk;

  if (stack.empty()) {
    return nullptr;
  }

  Value result = stack.back();
  stack.pop_back();
  return result;
}

Value VM::executePersistent(const BytecodeChunk &chunk, const std::string &function_name,
                            const std::vector<Value> &args) {
  const BytecodeChunk *saved_chunk = current_chunk;
  current_chunk = &chunk;

  const auto *entry = chunk.getFunction(function_name);
  if (!entry) {
    COMPILER_THROW("Function not found: " + function_name);
  }

  suspendGC();

  // Nested executePersistent calls (bc_execute_depth_ > 0) share globals
  // with the caller. Only the outermost call saves/restores globals.
  const bool isNested = bc_execute_depth_ > 0;
  std::unordered_map<std::string, Value> saved_globals;
  std::vector<GlobalsFrame> saved_globals_stack;
  if (!isNested) {
    // Save globals state (we may be inside a module closure that swapped
    // globals). The persistent execution needs root-level globals that
    // contain all host-registered globals (Type.isArray, math.PI, etc).
    saved_globals = globals;
    saved_globals_stack = globals_stack_;
  }

  // The caller (bc.execute_persistent host function) saves/restores
  // locals, stack, and frames. We only clear them here for the
  // persistent execution context.
  while (!stack.empty()) {
    stack.pop_back();
  }
  locals.clear();
  frame_count_ = 0;
  // DON'T reset heap - preserves user globals
  if (!host_globals_registered_) {
    registerDefaultHostGlobals();
    host_globals_registered_ = true;
  }
  registerDefaultPrototypes();
  open_upvalues.clear();
  has_current_exception_ = false;
  current_exception_ = nullptr;

  if (frame_arena_.size() <= frame_count_) {
    frame_arena_.push_back(CallFrame{entry, &chunk, 0, 0, 0, false, {}, {}, 0, {}});
  } else {
    frame_arena_[frame_count_] = CallFrame{entry, &chunk, 0, 0, 0, false, {}, {}, 0, {}};
  }
  frame_count_++;
  locals.resize(entry->local_count);

  if (!args.empty()) {
    if (entry->variadic_param_index != UINT32_MAX) {
      // Variadic function: allow >= variadic_param_index args
      if (args.size() < entry->variadic_param_index) {
        COMPILER_THROW("Argument count mismatch for entry function '" + function_name +
                       "' (expected at least " + std::to_string(entry->variadic_param_index) +
                       ", got " + std::to_string(args.size()) + ")");
      }
      // Copy fixed params
      for (uint32_t i = 0; i < entry->variadic_param_index; ++i) {
        if (i < args.size()) {
          locals[i] = args[i];
        }
      }
      // Pack remaining args into array at variadic_param_index
      auto arrRef = heap_.allocateArray();
      auto *arr = heap_.array(arrRef.id);
      for (size_t i = entry->variadic_param_index; i < args.size(); ++i) {
        arr->push_back(std::move(args[i]));
      }
      locals[entry->variadic_param_index] = Value::makeArrayId(arrRef.id);
    } else {
      // Non-variadic: exact match required
      if (args.size() != entry->param_count) {
        COMPILER_THROW("Argument count mismatch for entry function '" + function_name +
                       "' (expected " + std::to_string(entry->param_count) + ", got " +
                       std::to_string(args.size()) + ")");
      }
      for (uint32_t i = 0; i < entry->param_count; ++i) {
        locals[i] = args[i];
      }
    }
  }

  // A fresh top-level evaluation must not inherit the suspension record
  // left by the last driver-run goroutine slice. last_suspension_reason_
  // is a *record of how the previous dispatch exited* (e.g. a goroutine's
  // sleep parked its fiber and left SLEEP behind), but every dispatch op
  // bails to the slow path — which returns immediately — while it is set,
  // so the fresh eval executed zero instructions and REPL lines printed
  // nothing. Clear it: this frame is not resuming into a suspension.
  clearLastSuspension();
  runDispatchLoop(0);

  std::unordered_map<std::string, Value> lazyModuleUpdates;
  for (const auto &[name, desc] : lazy_modules_) {
    if (desc.loaded) {
      auto git = globals.find(name);
      if (git != globals.end()) {
        lazyModuleUpdates[name] = git->second;
        for (const auto &alias : desc.aliases) {
          auto aliasIt = globals.find(alias);
          if (aliasIt != globals.end()) {
            lazyModuleUpdates[alias] = aliasIt->second;
          }
        }
      }
    }
  }

  // Merge post-execution globals back into saved_globals so new REPL
  // definitions (functions, variables) persist across executePersistent calls.
  if (!isNested) {
    for (auto &[name, val] : globals) {
      saved_globals[name] = std::move(val);
    }

    // Restore globals state so the calling module context is unbroken
    globals = std::move(saved_globals);
    globals_stack_ = std::move(saved_globals_stack);
  }

  // Propagate lazy module objects to the restored globals
  for (const auto &[name, value] : lazyModuleUpdates) {
    globals[name] = value;
  }

  // Capture return value from the persistent execution's stack before
  // the host function restores the caller's state.
  Value persistent_result;
  if (!stack.empty()) {
    persistent_result = stack.back();
    stack.pop_back();
  }

  // Pin the result across the resumeGC() below. The value was just popped
  // off the stack, so the collector - which only scans the stack, locals,
  // globals and pinned external roots - can no longer see it. A heap result
  // (string, array, object) would be swept while it is still the return
  // value of this call. The pin is released when this scope ends, after
  // the caller has the value back.
  auto persistent_result_root = makeRoot(persistent_result);

  current_chunk = saved_chunk;
  resumeGC();

  if (persistent_result_root.get())
    persistent_result = *persistent_result_root.get();
  return persistent_result;
}

// ============================================================================

// ============================================================================

bool VM::evaluateConditionBytecode(uint32_t func_index, uint32_t ip) {
  //
  // Used by WatcherRegistry::onVariableChanged() to re-evaluate
  // reactive conditions when watched variables change.
  //
  // Approach:
  // 1. Create lightweight execution context (DependencyTrackerScope)
  // 2. Execute condition bytecode function
  // 3. Return top of stack as boolean
  //
  // Important: This runs in the current thread, not creating new fiber

  // Fall back to main_chunk_ when current_chunk is null (e.g. when
  // called from ExecutionEngine::executeFrame after executePersistent
  // has returned and cleared current_chunk).
  const BytecodeChunk *chunk = current_chunk;
  if (!chunk && main_chunk_) {
    chunk = main_chunk_.get();
  }
  if (!chunk) {
    return false;
  }

  // Get function by index from resolved chunk
  if (func_index >= chunk->getFunctionCount()) {
    return false;
  }

  const auto *func_entry = chunk->getFunction(func_index);
  if (!func_entry) {
    return false;
  }

  // Save current stack state (conditions shouldn't consume/modify main stack)
  std::vector<Value> saved_stack = stack;
  size_t saved_frame_count = frame_count_;
  auto saved_locals = locals;
  auto saved_frame_arena = frame_arena_;
  const BytecodeChunk *saved_chunk = current_chunk;
  current_chunk = chunk;

  try {
    // Execute function and get result
    (void)ip;
    Value func_value = Value::makeFunctionObjId(func_index);
    Value result = call(func_value, {});

    bool condition_result = toBool(result);

    stack = saved_stack;
    frame_count_ = saved_frame_count;
    locals = saved_locals;
    frame_arena_ = saved_frame_arena;
    current_chunk = saved_chunk;

    return condition_result;
  } catch (...) {
    stack = saved_stack;
    frame_count_ = saved_frame_count;
    locals = saved_locals;
    frame_arena_ = saved_frame_arena;
    current_chunk = saved_chunk;
    return false;
  }
}

Value VM::evaluateExpressionBytecode(uint32_t func_index, size_t ip) {
  if (!current_chunk || func_index >= current_chunk->getFunctionCount()) {
    return Value::makeNull();
  }

  std::vector<Value> saved_stack = stack;
  size_t saved_frame_count = frame_count_;
  auto saved_locals = locals;
  auto saved_frame_arena = frame_arena_;

  try {
    (void)ip;
    Value func_value = Value::makeFunctionObjId(func_index);
    Value result = call(func_value, {});

    stack = saved_stack;
    frame_count_ = saved_frame_count;
    locals = saved_locals;
    frame_arena_ = saved_frame_arena;

    return result;
  } catch (...) {
    stack = saved_stack;
    frame_count_ = saved_frame_count;
    locals = saved_locals;
    frame_arena_ = saved_frame_arena;
    return Value::makeNull();
  }
}

void VM::registerSignal(const std::string &name, uint32_t func_id) {
  auto tracker = std::make_shared<DependencyTracker>();
  DependencyTrackerScope scope(tracker);

  Value result = evaluateExpressionBytecode(func_id, 0);

  auto deps = tracker->getGlobalDependencies();

  setGlobal(name, result);

  SignalBinding binding;
  binding.name = name;
  binding.func_id = func_id;
  binding.ip = 0;
  binding.dependencies = std::move(deps);
  signalBindings_.push_back(std::move(binding));
}

void VM::processSignalBindings(const std::string &changed_var) {
  for (auto &binding : signalBindings_) {
    if (binding.dependencies.count(changed_var)) {
      auto tracker = std::make_shared<DependencyTracker>();
      DependencyTrackerScope scope(tracker);

      Value result = evaluateExpressionBytecode(binding.func_id, 0);

      binding.dependencies = tracker->getGlobalDependencies();

      setGlobal(binding.name, result);
    }
  }
}

// ============================================================================

// ============================================================================

VMExecutionResult::VMExecutionResult() : type(YIELD), result_value(nullptr) {}

// ============================================================================

// ============================================================================
//

// instruction in the current fiber, then returns control to the main loop.
//
// Key guarantee: No blocking. Always returns immediately after one instruction.
//
// Integration pattern in main loop:
//   while (scheduler.hasRunnable()) {
//     result = vm.executeOneStep(scheduler.current());
//     // Handle result (YIELD/SUSPENDED/RETURNED/ERROR)
//   }
//

VMExecutionResult VM::executeOneStep(Fiber *current_fiber) {
  if (!current_fiber) {
    return VMExecutionResult::Error("No current fiber");
  }

  current_executing_fiber_ = current_fiber;

  // For now, execute from current VM state

  // Check if we have frames to execute
  if (frame_count_ == 0) {
    current_executing_fiber_ = nullptr;
    return VMExecutionResult::Suspended();
  }

  try {
    // Get current frame state
    size_t active_frame_idx = frame_count_ - 1;
    const auto *function = frame_arena_[active_frame_idx].function;
    uint32_t ip = frame_arena_[active_frame_idx].ip;
    size_t entry_frame_count = frame_count_;

    // Boundary check - if IP past function end, return
    if (ip >= function->instructions.size()) {
      stack.push_back(nullptr);
      executeInstruction(Instruction{OpCode::RETURN});
      // After RETURN, check frame count to determine if function returned
      if (frame_count_ < entry_frame_count) {
        if (stack.empty()) {
          current_executing_fiber_ = nullptr;
          return VMExecutionResult::Returned(nullptr);
        }
        Value ret_val = stack.back();
        stack.pop_back();
        current_executing_fiber_ = nullptr;
        return VMExecutionResult::Returned(ret_val);
      }
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Yielded(nullptr);
    }

    // Get and execute instruction
    const auto &instruction = function->instructions[ip];

    // Track for profiling
    if (profiling_enabled_) {
      opcode_counts_[static_cast<uint8_t>(instruction.opcode)]++;
      executed_instructions_++;
    }

    // Trace instruction if tracing is enabled
    if (trace_execution_) {
      traceInstruction(instruction, function, frame_count_ - 1, ip);
    }

    // Execute the instruction
    executeInstruction(instruction);

    // Process any pending callbacks that resulted from instruction
    processPendingCalls();

    // Debugger breakpoint check
    if (debugger_attached_ && checkDebugBreak()) {
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::DebugBreak();
    }

    // Check if exit was requested during this instruction (from exit() host
    // function) Stop all goroutines immediately and return so the EventLoop
    // shuts down cleanly
    if (exit_requested_.load()) {
      if (scheduler_)
        scheduler_->stop();
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Returned(nullptr);
    }

    // Increment IP if the instruction didn't modify it (no CALL/RETURN)
    // MUST happen before suspension check so that on resume the IP already
    // points past the instruction that requested suspension.
    if (frame_count_ > 0) {
      active_frame_idx = frame_count_ - 1;
      if (frame_count_ == entry_frame_count && frame_arena_[active_frame_idx].ip == ip) {
        frame_arena_[active_frame_idx].ip++;
      } else if (frame_count_ > entry_frame_count) {
        frame_arena_[entry_frame_count - 1].ip++;
      }
    }

    if (suspension_requested_) {
      suspension_requested_ = false;

      // Suspend the current fiber with the stored reason and context
      // The context pointer contains thread_id or other relevant info
      void *context = suspension_context_;
      SuspensionReason reason = static_cast<SuspensionReason>(suspension_reason_);
      suspension_context_ = nullptr;

      if (current_fiber) {
        current_fiber->suspend(reason, context);

        if (reason == SuspensionReason::THREAD_JOIN) {
          uint32_t thread_id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(context));
          registerThreadWait(thread_id, current_fiber);
        }
      }

      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Suspended();
    }

    // Fiber-suspending host call: the instruction (CALL) left a Pending
    // marker; park the current goroutine on the pending token. Mirrors
    // the op_CALL fast-path check in VMDispatch.cpp.
    if (parkIfPendingCallResult()) {
      if (current_fiber) {
        current_fiber->suspend(SuspensionReason::AWAIT, nullptr);
      }
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Suspended();
    }

    // A suspension already transferred into last_suspension_* by a nested
    // runDispatchLoop inside a host wrapper (module-fn sleep: the wrapper
    // consumed suspension_requested_ and propagated (reason, context)
    // into last_*). Without this check, executeOneStep reports a normal
    // yield, the engine re-queues the goroutine, and it resumes at the
    // NEXT instruction — the sleep is silently dropped (async_mod.sleep
    // measured ~0ms via namespace calls).
    if (last_suspension_reason_ != 0 && current_fiber) {
      void *context = last_suspension_context_;
      auto reason = static_cast<SuspensionReason>(last_suspension_reason_);
      current_fiber->suspend(reason, context);
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Suspended();
    }

    // Return normal yield (instruction completed successfully)
    current_executing_fiber_ = nullptr;
    return VMExecutionResult::Yielded(nullptr);

  } catch (const ScriptThrow &thrown) {
    // Handle script-thrown exceptions
    ::havel::stdlib::notifyRuntimeError(thrown.value.toString());
    if (!handleScriptThrow(thrown.value)) {
      std::string stackTrace = buildStackTrace(frame_count_);
      uint32_t line = 0, column = 0;
      std::string srcFile;
      if (frame_count_ > 0) {
        auto &frame = frame_arena_[frame_count_ - 1];
        if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
          const auto loc = nearestSourceLocation(*frame.function, frame.ip);
          line = loc.line;
          column = loc.column;
          srcFile = loc.filename;
        }
      }
      std::string errorMsg = "Uncaught exception: " + toString(thrown.value);
      if (line > 0 && !srcFile.empty()) {
        errorMsg = ::havel::ErrorPrinter::formatErrorFromFile("Runtime Error", errorMsg, srcFile,
                                                              (size_t)line, (size_t)column, 0);
      } else if (line > 0) {
        errorMsg += " at line " + std::to_string(line);
      }
      current_executing_fiber_ = nullptr;
      return VMExecutionResult::Error(errorMsg);
    }
    // Exception was caught and handled
    current_executing_fiber_ = nullptr;
    return VMExecutionResult::Yielded(nullptr);

  } catch (const std::runtime_error &e) {
    std::string msg = e.what();
    if (frame_count_ > 0) {
      auto &frame = frame_arena_[frame_count_ - 1];
      if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
        const auto loc = nearestSourceLocation(*frame.function, frame.ip);
        if (loc.line > 0) {
          if (!loc.filename.empty()) {
            msg = ::havel::ErrorPrinter::formatErrorFromFile("Runtime Error", msg, loc.filename,
                                                             (size_t)loc.line, (size_t)loc.column,
                                                             (size_t)loc.length);
          } else {
            msg += " at " + std::to_string(loc.line) + ":" + std::to_string(loc.column);
          }
        }
      }
    }
    current_executing_fiber_ = nullptr;
    return VMExecutionResult::Error(msg);
  } catch (const std::exception &e) {
    current_executing_fiber_ = nullptr;
    return VMExecutionResult::Error(std::string("VM exception: ") + e.what());
  }

  current_executing_fiber_ = nullptr;
  return VMExecutionResult::Yielded(nullptr);
}

// ============================================================================

// ============================================================================

/**
 * loadFiberState - Copy fiber's suspended state into VM's global state
 *
 * Called before executeOneStep() to restore a fiber that is resuming.
 * @param fiber The Fiber being resumed (must have suspended state)
 */
void VM::loadFiberState(Fiber *fiber) {
  if (!fiber) {
    return; // No-op for null fiber
  }

  // STEP 1: Clear VM's current execution state
  // These will be repopulated from the fiber
  stack.clear();
  locals.clear();
  immutable_locals_.clear();
  frame_count_ = 0;

  // STEP 2: Restore operand stack from fiber's stack
  // FiberStack is bottom-to-top like the VM's flat operand vector.
  const auto &fiber_stack_data = fiber->stack.data();
  const size_t fiber_sp = fiber->stack.size();
  stack.assign(fiber_stack_data.begin(), fiber_stack_data.begin() + fiber_sp);

  // STEP 3: Restore locals from fiber's map into VM's vector
  // VM locals is a vector indexed by absolute position
  // We iterate fiber's map and restore to the correct index
  if (!fiber->locals.empty()) {
    // Find the maximum local index to know how big to make locals vector
    size_t max_local = 0;
    for (const auto &[name, value] : fiber->locals) {
      // Extract numeric index from "_local_N" key
      if (name.find("_local_") == 0) {
        size_t idx = std::stoull(name.substr(7));
        if (idx > max_local)
          max_local = idx;
      }
    }

    // Resize locals to hold all saved locals in correct positions
    locals.resize(max_local + 1, Value::makeNull());

    // Restore each local to its original position
    for (const auto &[name, value] : fiber->locals) {
      if (name.find("_local_") == 0) {
        size_t idx = std::stoull(name.substr(7));
        if (idx < locals.size()) {
          locals[idx] = value;
        }
      }
    }
  }

  // STEP 4: Restore call stack from fiber's call_stack
  // Copy each CallFrame from Fiber to VM's frame arena
  for (const auto &fiber_frame : fiber->call_stack) {
    // Allocate a CallFrame in VM's frame arena
    if (frame_arena_.size() <= frame_count_) {
      frame_arena_.push_back(CallFrame());
    }

    auto &vm_frame = frame_arena_[frame_count_];

    // Resolve function pointer from function_id using the saved chunk
    const BytecodeChunk *resolve_chunk = fiber_frame.chunk_ptr;
    if (fiber_frame.function_id == 0xFFFFFFFF) {
      vm_frame.function = nullptr; // Special marker for hotkey action
    } else if (resolve_chunk && fiber_frame.function_id < resolve_chunk->getFunctionCount()) {
      vm_frame.function = resolve_chunk->getFunction(fiber_frame.function_id);
      vm_frame.chunk = resolve_chunk;
    } else if (current_chunk && fiber_frame.function_id < current_chunk->getFunctionCount()) {
      // Fallback: resolve from current chunk if no saved chunk
      vm_frame.function = current_chunk->getFunction(fiber_frame.function_id);
      vm_frame.chunk = current_chunk;
      ::havel::debug("[VM] loadFiberState: No saved chunk, resolved function "
                     "{} from current chunk",
                     fiber_frame.function_id);
    }

    if (!vm_frame.function && fiber_frame.function_id != 0xFFFFFFFF) {
      ::havel::warn("[VM] loadFiberState: Could not resolve function {} (chunk_ptr={})",
                    fiber_frame.function_id, (void *)resolve_chunk);
    }

    vm_frame.ip = fiber_frame.ip;
    vm_frame.locals_base = fiber_frame.locals_base;
    vm_frame.closure_id = fiber_frame.closure_id;
    vm_frame.stack_depth = fiber_frame.stack_depth;
    vm_frame.owns_globals = fiber_frame.owns_globals;

    // Convert try_stack: both have same structure but different types
    vm_frame.try_stack.clear();
    for (const auto &handler : fiber_frame.try_stack) {
      vm_frame.try_stack.push_back(VM::TryHandler{handler.catch_ip, handler.finally_ip,
                                                  handler.finally_return_ip, handler.stack_depth});
    }
    // Restore defers registered before the suspension (see saveFiberState).
    vm_frame.defer_stack = fiber_frame.defer_stack;

    frame_count_++;
  }

  // STEP 5: Restore current_chunk from the topmost frame's chunk
  // This is critical for LOAD_GLOBAL and other chunk-dependent operations
  if (frame_count_ > 0) {
    const auto &top_frame = frame_arena_[frame_count_ - 1];
    if (top_frame.chunk) {
      current_chunk = top_frame.chunk;
    }

    // The fiber->ip tells us where to resume in the current chunk
    // This was saved during the previous suspension
    frame_arena_[frame_count_ - 1].ip = fiber->ip;
  }

  // STEP 6: Reattach globals scope if the ambient globals lost script keys.
  // Under GC churn a goroutine resumes against a module sidecar map lacking
  // script globals, so every global read fails. Merge missing keys BACK into
  // ambient instead of wholesale-replacing it — replacing destroys the
  // goroutine's live progress (e.g. tick_in=5 reset to spawn-time 0) and
  // produces resetting tick sequences.
  //
  // Merge source priority (most fresh first):
  //   1. fiber->saved_globals — refreshed on every saveFiberState, holds the
  //      goroutine's last-live progress. Preserves shared-write values main
  //      wrote too (main and goroutine share ambient, which was copied here).
  //   2. spawn_globals_snapshot_ — spawn-time copy, used only on first run
  //      (before any save). Stale, but better than nothing.
  // ambient stays primary: merges only add missing keys, never overwrite, so
  // shared-write semantics are preserved when ambient is the right map.

  // STEP 6a: Restore the fiber's globals stack. Suspension can happen inside
  // a module-fn call whose wrapper pushed the caller's (script) globals onto
  // globals_stack_ and swapped ambient to the module map. saveFiberState
  // preserved that stack in fiber->saved_globals_stack; without restoring it
  // here, the resume loses the pushed script map entirely — later returns pop
  // foreign entries and names written by the goroutine's script frames before
  // the module call (e.g. a nested-capture counter's `count`) vanish from
  // ambient.
  //
  // Merge, never wholesale-replace: the saved stack holds deep copies taken
  // at suspension. While the fiber was parked, timer callbacks and other
  // goroutines can write into the maps still on the LIVE globals_stack_ (see
  // STORE_GLOBAL's pushed-map mirroring for the debounce counter case).
  // Replacing the stack with the stale copies threw those writes away, so
  // async_mod.debounce's counter reset to 0 after every sleep. The live
  // maps stay primary; saved entries only fill missing depths/keys.
  if (fiber->has_saved_globals && !fiber->saved_globals_stack.empty()) {
    if (globals_stack_.size() < fiber->saved_globals_stack.size()) {
      globals_stack_.resize(fiber->saved_globals_stack.size());
    }
    for (size_t gsi = 0; gsi < fiber->saved_globals_stack.size(); ++gsi) {
      auto &live_frame = globals_stack_[gsi];
      auto &saved_frame = fiber->saved_globals_stack[gsi];
      if (live_frame.first.empty()) {
        // Wholesale install of a saved (suspension-time) copy. Tag it:
        // popGlobals' stale-frame guard needs to know this frame's content
        // can be older than live ambient writes made while the fiber was
        // parked (main-fiber accumulators, goroutine globals churn).
        live_frame.first = std::move(saved_frame.first);
        live_frame.second = std::move(saved_frame.second);
        live_frame.fiber_restored = true;
        live_frame.owner = fiber;
        continue;
      }
      if (!live_frame.second && saved_frame.second) {
        live_frame.second = saved_frame.second;
      }
      for (const auto &[k, v] : saved_frame.first) {
        if (!live_frame.first.count(k)) {
          live_frame.first.emplace(k, v);
        }
      }
    }
    globals_mirror_object_id_ = fiber->saved_globals_mirror_id;
  }
  uint32_t top_closure_id = UINT32_MAX;
  if (frame_count_ > 0)
    top_closure_id = frame_arena_[frame_count_ - 1].closure_id;

  std::vector<std::pair<std::string, Value>> missing_keys;
  auto consider_source = [&](const std::unordered_map<std::string, Value> &src) {
    for (const auto &[k, v] : src) {
      if (!globals.count(k)) {
        missing_keys.emplace_back(k, v);
      }
    }
  };

  const bool has_fresh = fiber->has_saved_globals && !fiber->saved_globals.empty();
  if (has_fresh) {
    consider_source(fiber->saved_globals);
  } else {
    auto snapIt = spawn_globals_snapshot_.find(top_closure_id);
    if (snapIt != spawn_globals_snapshot_.end() && !snapIt->second->empty()) {
      consider_source(*snapIt->second);
    }
  }

  if (!missing_keys.empty()) {
    ::havel::debug("[VM] loadFiberState: merging {} missing globals keys from {}",
                   missing_keys.size(), has_fresh ? "fiber saved_globals" : "spawn snapshot");
    for (auto &[k, v] : missing_keys) {
      globals.emplace(std::move(k), std::move(v));
    }
  }
}

/**
 * saveFiberState - Copy VM's current execution state back to fiber
 *
 * Called after executeOneStep() to persist the fiber's progress.
 * Preserves all state so the fiber can be resumed later.
 * @param fiber The Fiber being suspended (receives current VM state)
 */
void VM::saveFiberState(Fiber *fiber) {
  if (!fiber) {
    return; // No-op for null fiber
  }

  // STEP 1: Save operand stack from VM back to fiber's stack
  // Operand stack is a flat vector in bottom-to-top order; the fiber's
  // stack holds the same shape, so bulk-assign replaces the old LIFO
  // extraction (std::stack copy + reverse push).
  fiber->stack.assign(stack);

  // STEP 2: Save locals from VM's vector back to fiber's map
  fiber->locals.clear();
  for (size_t i = 0; i < locals.size(); ++i) {
    std::string key = "_local_" + std::to_string(i);
    fiber->locals[key] = locals[i];
  }

  // STEP 3: Save call stack from VM back to fiber's call_stack
  fiber->call_stack.clear();
  for (size_t i = 0; i < frame_count_; ++i) {
    const auto &vm_frame = frame_arena_[i];

    // We need to create instances of the Fiber CallFrame type
    // The type in fiber->call_stack is havel::compiler::CallFrame (from
    // Fiber.hpp) We're currently inside VM class scope, so we need to
    // explicitly qualify

    // Get the correct CallFrame type from what fiber expects
    // by using a typedef based on fiber's vector
    using FiberCallFrameType = typename decltype(fiber->call_stack)::value_type;
    using TryHandlerType = typename FiberCallFrameType::TryHandler;

    FiberCallFrameType fiber_cf;
    fiber_cf.ip = vm_frame.ip;
    fiber_cf.locals_base = vm_frame.locals_base;
    fiber_cf.closure_id = vm_frame.closure_id;
    fiber_cf.arg_count = 0;
    fiber_cf.stack_depth = vm_frame.stack_depth;
    fiber_cf.owns_globals = vm_frame.owns_globals;
    fiber_cf.chunk_ptr = vm_frame.chunk;
    if (vm_frame.function && vm_frame.chunk) {
      fiber_cf.function_id = vm_frame.chunk->getFunctionIndex(vm_frame.function);
    } else {
      fiber_cf.function_id = 0;
    }

    // Convert try_stack: both have same structure but different types
    fiber_cf.try_stack.clear();
    for (const auto &vm_handler : vm_frame.try_stack) {
      fiber_cf.try_stack.push_back(TryHandlerType{vm_handler.catch_ip, vm_handler.finally_ip,
                                                  vm_handler.finally_return_ip,
                                                  vm_handler.stack_depth});
    }
    // Persist defers: suspending goroutines must run their deferred
    // closures after resume, on frame exit (doReturn reads defer_stack).
    fiber_cf.defer_stack = vm_frame.defer_stack;

    fiber->call_stack.push_back(fiber_cf);
  }

  // STEP 4: Save current instruction pointer
  if (frame_count_ > 0) {
    fiber->ip = frame_arena_[frame_count_ - 1].ip;
  }

  // STEP 5: Refresh the per-fiber fresh-globals fallback. loadFiberState
  // uses this (in preference to the stale spawn-time snapshot) when
  // ambient globals is a churned sidecar missing script keys — merging
  // the LAST saved values keeps the goroutine's live progress (e.g.
  // tick_in=5 survives a GC-churned ambient that lost it) without
  // breaking shared-write semantics (ambient stays the primary map).
  fiber->saved_globals = globals;
  // SavedGlobalsFrame (Fiber.hpp) is a plain pair; GlobalsFrame carries the
  // fiber_restored tag, which is live-stack bookkeeping only — drop it here.
  fiber->saved_globals_stack.clear();
  fiber->saved_globals_stack.reserve(globals_stack_.size());
  for (const auto &gf : globals_stack_) {
    fiber->saved_globals_stack.emplace_back(gf.first, gf.second);
  }
  fiber->saved_globals_mirror_id = globals_mirror_object_id_;
  fiber->has_saved_globals = true;

  // STEP 6: Update fiber state if needed
  // Don't change the suspended_reason - that was set when suspension occurred
  // Just ensure the fiber's state reflects current execution point
}

// Materialize the JIT-path argument vector for `func`. The compiled code
// seeds its params from args_ptr[0..param_count-1] unconditionally, so a
// call that omits default-args must be padded to param_count exactly the
// way the interpreter's local initialization does: default_values[i] when
// present (fresh array for the `= []` sentinel), null otherwise. Without
// this the compiled function reads past the caller's args array and
// computes on garbage (observed: default-arg functions returning garbage
// denormal doubles once tiered; scripts/smoke/chunk_navigator.hv).
static std::vector<Value> jitCallArgs(const BytecodeFunction &func, const std::vector<Value> &args,
                                      GCHeap &heap) {
  if (args.size() >= func.param_count) {
    return args;
  }
  std::vector<Value> out(func.param_count);
  for (uint32_t i = 0; i < func.param_count; ++i) {
    if (i < args.size()) {
      out[i] = args[i];
    } else if (i < func.default_values.size() && func.default_values[i].has_value()) {
      const auto &dv = func.default_values[i].value();
      out[i] = dv.isDefaultArraySentinel() ? Value::makeArrayId(heap.allocateArray().id) : dv;
    } else {
      // Matches the interpreter: no arg and no literal default leaves the
      // local null (non-literal defaults are a function prologue that
      // tests exactly this null).
      out[i] = Value::makeNull();
    }
  }
  return out;
}

VM::GoroutineCallResult VM::startGoroutineCall(const Value &callable,
                                               const std::vector<Value> &args,
                                               Value *out_result) {
  // Clear VM state for fresh goroutine context
  while (!stack.empty())
    stack.pop_back();
  locals.clear();
  immutable_locals_.clear();
  frame_count_ = 0;

  // Resolve the callable's identity + chunk in ONE place.
  // The Value is the single source of truth — no caller-side chunk pinning
  // is needed.
  uint32_t function_id = 0;
  uint32_t closure_id = 0;
  const BytecodeChunk *resolve_chunk = nullptr;
  std::shared_ptr<BytecodeChunk> chunk_pin; // keeps chunk alive across ticks

  if (callable.isClosureId()) {
    closure_id = callable.asClosureId();
    auto *closure = heap_.closure(closure_id);
    if (closure) {
      function_id = closure->function_index;
      if (closure->chunk_ref) {
        resolve_chunk = closure->chunk_ref.get();
        chunk_pin = closure->chunk_ref;
      } else if (closure->chunk) {
        resolve_chunk = closure->chunk;
      }
    }
  } else if (callable.isFunctionObjId()) {
    function_id = callable.asFunctionObjId();
    // Bare function id — search all chunks the VM knows about.
    // Prefer current_chunk (fast path), then module/persistent chunks.
    const BytecodeChunk *current = current_chunk;
    if (current && current->getFunction(function_id)) {
      resolve_chunk = current;
      chunk_pin = findOwningChunk(current);
    }
    if (!resolve_chunk) {
      if (main_chunk_ && main_chunk_->getFunction(function_id)) {
        resolve_chunk = main_chunk_.get();
        chunk_pin = main_chunk_;
      } else {
        for (auto &pc : persistent_chunks_) {
          if (pc && pc->getFunction(function_id)) {
            resolve_chunk = pc.get();
            chunk_pin = pc;
            break;
          }
        }
      }
      if (!resolve_chunk) {
        for (auto &[_, mc] : module_chunks_) {
          if (mc && mc->getFunction(function_id)) {
            resolve_chunk = mc.get();
            chunk_pin = mc;
            break;
          }
        }
      }
    }
    // Wrap as closure on the fly so upvalues/module-globals are preserved
    // across goroutine suspensions. This mirrors the doCall path.
    if (resolve_chunk && resolve_chunk->getFunction(function_id)) {
      auto closureRef = heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = function_id,
                                                                     .chunk_index = 0,
                                                                     .chunk = resolve_chunk,
                                                                     .chunk_ref = chunk_pin,
                                                                     .module_globals = nullptr,
                                                                     .upvalues = {}});
      closure_id = closureRef.id;
    }
  } else {
    ::havel::error("[VM] startGoroutineCall(Value): unsupported callable kind");
    return GoroutineCallResult::Failed;
  }

  // A suspended module call leaves the module fn's CALLER map pushed onto
  // globals_stack_ (see the module_fn/closure wrapper suspension paths) —
  // and the VM ambient still holds the MODULE's map. A goroutine starting
  // here is a fresh script-level entry (Created spawns, update ticks): it
  // must run against the script scope, not the module sidecar. Copy the
  // pushed map into ambient WITHOUT popping it — the suspended module
  // frame's eventual RET still owns the pop.
  if (!globals_stack_.empty()) {
    globals = globals_stack_.back().first;
    globals_identity_ = globals_stack_.back().second;
  }

  // Install the goroutine's spawn-time globals snapshot only when the
  // ambient globals is missing keys the snapshot carries. Merge those keys
  // INTO ambient rather than replacing the whole map: ambient may be the
  // live shared script map (carrying main-script writes made after spawn,
  // e.g. loop counters) while the snapshot is a module sidecar copied at
  // spawn from inside a module function. Replacing would throw away script
  // globals such as imported names (see test_go_cross_chunk.hv), and
  // wholesale swapping would also clobber main's live globals and re-run
  // stale iterations. Merging preserves ambient and adds anything the
  // snapshot carries that ambient lacks.
  auto snapIt = spawn_globals_snapshot_.find(closure_id);
  if (snapIt != spawn_globals_snapshot_.end() && !snapIt->second->empty()) {
    for (const auto &[k, v] : *snapIt->second) {
      if (!globals.count(k)) {
        globals.emplace(k, v);
      }
    }
  }

  // Closure population failed (same as last resort).
  if (!resolve_chunk && current_chunk && current_chunk->getFunction(function_id)) {
    resolve_chunk = current_chunk;
    chunk_pin = findOwningChunk(current_chunk);
    ::havel::warn("[VM] WARNING: goroutine resolved through current_chunk fallback."
                  " Caller failed to preserve chunk identity in callable Value.");
  }

  if (!resolve_chunk) {
    ::havel::error("[VM] startGoroutineCall: no chunk available for function {}", function_id);
    return GoroutineCallResult::Failed;
  }

  auto *func = resolve_chunk->getFunction(function_id);
  if (!func) {
    ::havel::error("[VM] startGoroutineCall: function {} not found in chunk "
                   "({} functions)",
                   function_id, resolve_chunk->getFunctionCount());
    return GoroutineCallResult::Failed;
  }

  current_chunk = resolve_chunk;
  (void)chunk_pin; // held implicitly via the closure we allocated/looked-up

  func->execution_count++;
  profiler_.recordFunctionCall(current_chunk ? current_chunk->getFunctionIndex(func) : 0);
  if (func->execution_count == 1000 && hot_func_cb_ && !debugger_attached_) {
    hot_func_cb_(*func);
  }
  // Invocation-driven tiering (TODO #25): functions hot without arithmetic
  // feedback (string/object churn, dispatch loops) still tier up here.
  maybeTierUp(*func, func->execution_count, "invocation");

  if (func->jit_compiled && backend_ && !debugger_attached_ && !callable.isClosureId()) {
    if (debugging::debug_io)
      ::havel::debug("[VM] JIT path: func={} callable_is_closure={} "
                     "jit_compiled={} debugger={}",
                     func->name, callable.isClosureId(), func->jit_compiled, debugger_attached_);
    uint32_t prev_jit_closure = setJITActiveClosurePublic(closure_id);
    try {
      Value jit_result;
      const std::vector<Value> jit_args = jitCallArgs(*func, args, heap_);
      if (backend_->execute(this, func->name, jit_args, &jit_result)) {
        setJITActiveClosurePublic(prev_jit_closure);
        // Hand the return value back so a goroutine parked on a join of
        // this one can deliver it. Without this the JIT path dropped the
        // result and the joiner saw null.
        if (out_result) {
          *out_result = jit_result;
        }
        return GoroutineCallResult::JITExecuted;
      }
      setJITActiveClosurePublic(prev_jit_closure);
      // Backend declined to execute; fall through to interpreter path.
    } catch (const JitCoroutineSignal &) {
      setJITActiveClosurePublic(prev_jit_closure);
      // Fall through to interpreter path
    }
  } else {
    if (debugging::debug_io)
      ::havel::debug("[VM] JIT skipped: func={} callable_is_closure={} "
                     "jit_compiled={} debugger={}",
                     func->name, callable.isClosureId(), func->jit_compiled, debugger_attached_);
  }

  // Push args onto VM stack
  for (const auto &arg : args) {
    stack.push_back(arg);
  }

  // Set up locals with room for params + locals
  size_t needed = std::max(func->local_count, func->param_count);
  locals.resize(needed, nullptr);

  // Handle variadic parameters for goroutine entry function
  if (func->variadic_param_index != UINT32_MAX) {
    // Variadic function: allow >= variadic_param_index args
    if (args.size() < func->variadic_param_index) {
      COMPILER_THROW("Argument count mismatch for goroutine entry function '" + func->name +
                     "' (expected at least " + std::to_string(func->variadic_param_index) +
                     ", got " + std::to_string(args.size()) + ")");
    }
    // Copy fixed params
    for (uint32_t i = 0; i < func->variadic_param_index; ++i) {
      if (i < args.size()) {
        locals[i] = args[i];
      }
    }
    // Pack remaining args into array at variadic_param_index
    auto arrRef = heap_.allocateArray();
    auto *arr = heap_.array(arrRef.id);
    for (size_t i = func->variadic_param_index; i < args.size(); ++i) {
      arr->push_back(std::move(args[i]));
    }
    locals[func->variadic_param_index] = Value::makeArrayId(arrRef.id);
  } else if (!args.empty()) {
    // Non-variadic: exact match required (or fewer args for defaults)
    for (uint32_t i = 0; i < func->param_count && i < args.size(); ++i) {
      locals[i] = args[i];
    }
  } else {
    // No args provided
    for (uint32_t i = 0; i < func->param_count; ++i) {
      locals[i] = Value::makeNull();
    }
  }

  // Set up the initial call frame
  size_t stack_depth = stack.size();
  CallFrame cf;
  cf.function = func;
  cf.chunk = resolve_chunk;
  cf.ip = 0;
  cf.locals_base = 0;
  cf.closure_id = closure_id;
  cf.stack_depth = static_cast<uint32_t>(stack_depth);

  if (frame_arena_.size() <= frame_count_) {
    frame_arena_.push_back(std::move(cf));
  } else {
    frame_arena_[frame_count_] = std::move(cf);
  }
  frame_count_++;

  return GoroutineCallResult::Interpreter;
}

// Legacy bridge: take (function_id, closure_id, fallback_chunk) and route
// through startGoroutineCall(Value).
VM::GoroutineCallResult VM::startGoroutineCall(uint32_t function_id, uint32_t closure_id,
                                               const std::vector<Value> &args,
                                               const BytecodeChunk *fallback_chunk) {
  // Prefer closure form when available (carries chunk_ref).
  Value callable =
      closure_id > 0 ? Value::makeClosureId(closure_id) : Value::makeFunctionObjId(function_id);

  // If fallback_chunk is provided and contains the function, synthesize a
  // closure pinned to that chunk so the Value-based path uses it.
  if (fallback_chunk && fallback_chunk->getFunction(function_id)) {
    auto pin = findOwningChunk(fallback_chunk);
    if (pin) {
      auto closureRef = heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = function_id,
                                                                     .chunk_index = 0,
                                                                     .chunk = fallback_chunk,
                                                                     .chunk_ref = pin,
                                                                     .module_globals = nullptr,
                                                                     .upvalues = {}});
      callable = Value::makeClosureId(closureRef.id);
    }
  }
  return startGoroutineCall(callable, args);
}

bool VM::executeDirectCallThunk(const DirectCallThunk &thunk) {
  for (const auto &call : thunk.calls) {
    if (call.host_func_idx >= host_function_names_.size())
      return false;
    const std::string &name = host_function_names_[call.host_func_idx];
    auto it = host_functions.find(name);
    if (it == host_functions.end())
      return false;
    it->second(call.args);
  }
  return true;
}

// ============================================================================

// ============================================================================

void VM::registerThreadWait(uint32_t thread_id, Fiber *fiber) {
  if (!fiber) {
    return;
  }

  std::unique_lock<std::shared_mutex> lock(thread_wait_mutex_);
  thread_wait_map_[thread_id] = fiber;
}

// ============================================================================
// CALLER INFO - Access call stack for reflection
// ============================================================================

VM::CallerInfo VM::getCallerInfo(int depth) const {
  CallerInfo info;
  // Frame 0 is current function, so caller is at frame_count_ - 2 - depth
  if (frame_count_ < 2)
    return info;

  int targetFrame = static_cast<int>(frame_count_) - 2 - depth;
  if (targetFrame < 0 || static_cast<size_t>(targetFrame) >= frame_count_) {
    return info;
  }

  const auto &frame = frame_arena_[static_cast<size_t>(targetFrame)];
  if (frame.function) {
    info.function = frame.function->name;
    uint32_t ip = frame.ip;
    if (ip < frame.function->instruction_locations.size()) {
      const auto &loc = frame.function->instruction_locations[ip];
      info.line = loc.line;
      info.column = loc.column;
    }
    info.file = frame.function->source_file;
  }
  return info;
}

Fiber *VM::getThreadWaitingFiber(uint32_t thread_id) const {
  std::shared_lock<std::shared_mutex> lock(thread_wait_mutex_);
  auto it = thread_wait_map_.find(thread_id);
  return it != thread_wait_map_.end() ? it->second : nullptr;
}

void VM::unregisterThreadWait(uint32_t thread_id) {
  std::unique_lock<std::shared_mutex> lock(thread_wait_mutex_);
  thread_wait_map_.erase(thread_id);
}

std::vector<uint32_t> VM::getWaitingThreadIds() const {
  std::shared_lock<std::shared_mutex> lock(thread_wait_mutex_);
  std::vector<uint32_t> result;
  result.reserve(thread_wait_map_.size());
  for (const auto &[thread_id, fiber] : thread_wait_map_) {
    if (fiber) {
      result.push_back(thread_id);
    }
  }
  return result;
}

// ============================================================================
// CHANNEL WAIT REGISTRATION
// ============================================================================

void VM::registerChannelWait(uint32_t channel_id, Fiber *fiber) {
  if (!fiber)
    return;
  std::unique_lock<std::shared_mutex> lock(channel_wait_mutex_);
  channel_wait_map_[channel_id] = fiber;
}

Fiber *VM::resumeChannelWait(uint32_t channel_id) {
  std::unique_lock<std::shared_mutex> lock(channel_wait_mutex_);
  auto it = channel_wait_map_.find(channel_id);
  if (it != channel_wait_map_.end()) {
    Fiber *fiber = it->second;
    channel_wait_map_.erase(it);
    // Unpark the goroutine in the scheduler so it gets scheduled again
    if (scheduler_) {
      Scheduler::Goroutine *g = scheduler_->findGoroutineByFiber(fiber);
      if (g) {
        scheduler_->unpark(g);
      }
    }
    return fiber;
  }
  return nullptr;
}

bool VM::hotkeyConditionAllows(Scheduler::Goroutine *g) {
  if (!g || !g->persistent || g->hotkey_condition_callback_id == 0)
    return true;

  auto condVal = externalRootValue(g->hotkey_condition_callback_id);
  if (!condVal)
    return true;

  // Focus transitions race the press. The old code dropped the cache and
  // re-queried X11 SYNCHRONOUSLY on the input thread on every press: under
  // X11/IO stall that wedged the whole event loop (all hotkeys stalled,
  // evdev SYN_DROPPED). Freshness now comes from the worker-published
  // focus serial: window-dependent conditions fail CLOSED until the cache
  // reflects the latest focus event, and the refresh kick never blocks.
  // Var-only conditions (plk, mode2, ...) are unaffected.
  const bool uses_window_state =
      g->hotkey_condition_deps.find("window") != g->hotkey_condition_deps.end();
  if (context_ && context_->windowManager) {
    if (uses_window_state && !WindowManager::ActiveWindowGateFresh()) {
      WindowManager::RequestActiveWindowRefresh();
      g->state = Scheduler::GoroutineState::Suspended;
      g->suspension_reason.store(Scheduler::SuspensionReason::HotkeyWait,
                                 std::memory_order_release);
      if (g->fiber) {
        g->fiber->state = FiberState::SUSPENDED;
        g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
      }
      if (scheduler_ && scheduler_->current() == g)
        scheduler_->clearCurrent();
      return false;
    }
    // Nonblocking, coalesced refresh kick (no synchronous X11 call).
    WindowManager::RequestActiveWindowRefresh();
  }
  bool prev_result = g->hotkey_condition_last_result;
  g->hotkey_condition_last_result = false;
  bool conditionMet = false;
  try {
    // callFunctionSync, not call(): current_chunk may be null before any
    // goroutine has set it. It has a null-chunk fallback via main_chunk_.
    Value result = callFunctionSync(*condVal, {});
    conditionMet = toBool(result);
  } catch (const std::exception &e) {
    ::havel::error("[VM] conditional hotkey '{}' condition threw: {}", g->hotkey_condition_alias,
                   e.what());
    conditionMet = false;
  }

  // Gate trace: the press arrived, the condition ran live, here is the
  // decision. Cross-reference against the [Havel] cond ... TRANSITION lines
  // (grab toggles) to see whether a wrong-window fire was a stale window
  // read inside this eval (gate said true but window had changed) or a
  // grab/ungrab ordering gap (gate false, OS still routing keys to us).
  if (debugging::debug_hotkeys) {
    ::havel::debug("[VM] gate gid={} key='{}' t={}us allow={} (prev={})", g->id,
                   g->hotkey_condition_alias,
                   std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count(),
                   conditionMet, prev_result);
  }
  // Self-heal: if the live eval contradicts the last recorded result, the
  // dep-driven re-eval never observed the change (window-namespace
  // conditions track only the static "window" global, which nothing
  // stores to, so no VAR_CHANGED ever fires for them). Sync OS grab +
  // context grab NOW, by id, so a stale grab stops consuming the key.
  // Without this, a hotkey whose condition read true at registration kept
  // its OS grab armed forever: the gate blocked the body but the keypress
  // was still eaten by the handler.
  if (conditionMet != prev_result) {
    if (context_ && context_->hotkeyManager && g->hotkey_os_id > 0)
      static_cast<havel::HotkeyManager *>(context_->hotkeyManager)
          ->SetHotkeyGrabById(g->hotkey_os_id, conditionMet);
    if (!g->hotkey_id.empty())
      ::havel::stdlib::HotkeyModule::setGrabById(*this, g->hotkey_id, conditionMet);
  }
  if (conditionMet) {
    g->hotkey_condition_last_result = true;
    return true;
  }

  // Re-park: the body must not run. The dependency-driven re-evaluation
  // (onVariableChanged) unparks it when the condition turns true again.
  g->state = Scheduler::GoroutineState::Suspended;
  g->suspension_reason.store(Scheduler::SuspensionReason::HotkeyWait, std::memory_order_release);
  if (g->fiber) {
    g->fiber->state = FiberState::SUSPENDED;
    g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
  }
  if (scheduler_ && scheduler_->current() == g) {
    scheduler_->clearCurrent();
  }
  return false;
}

void VM::runDispatchLoop(size_t stop_frame_depth) {
  static const bool _trace = std::getenv("HAVEL_TRACE_CYCLE");
  // Heap owner fast path for read accessors: the dispatch thread owns the
  // heap (cross-thread work arrives via deferToVM/EventQueue on this
  // thread), so closure/array/object lookups below skip the heap mutex.
  heap_.setOwnerThread();
  // VM-thread ownership guard: latch dispatch to this thread for the
  // duration (nested re-entry keeps the original latch). Every exit path
  // below must unlatch; the guard struct covers exceptions too.
  latchDispatchThread();
  struct DispatchLatchGuard {
    VM &vm;
    ~DispatchLatchGuard() { vm.unlatchDispatchThread(); }
  } _latch_guard{*this};
  Fiber *saved_fiber_flag = current_executing_fiber_;
  const bool has_instruction_limit = (max_instructions_ > 0);
  const bool has_timer = static_cast<bool>(timer_check_func_);
  const bool has_profiling = profiling_enabled_;
  const bool has_tracing = trace_execution_;

  // The instruction limit no longer forces the slow path: the fast path
  // enforces the limit at its own periodic checkpoint (see
  // checkFastPathInstructionLimit). Excluding the fast path here changed
  // scheduling behaviour - the fast path observes a suspension request
  // every 8192 instructions, the slow path every instruction - and that
  // difference is load-bearing for the conditional-hotkey yield pump.
  const bool use_fast_path = !debugger_attached_ && !has_profiling && !has_tracing;

  if (g_sleep_trace) {
    // fprintf(stderr, "[SLEEPDBG] runDispatchLoop enter stop=%zu frames=%zu last=%d susp=%d\n",
    // stop_frame_depth, frame_count_, (int)last_suspension_reason_, (int)suspension_requested_);
    if (last_suspension_reason_ != 0) {
      for (size_t fi = 0; fi < frame_count_ && fi < 6; ++fi) {
        // fprintf(stderr, "[SLEEPDBG]   rdl-reenter frame[%zu] fn=%s ip=%u\n", fi, fnName,
        // (uint32_t)frame_arena_[fi].ip);
      }
    }
  }

  if (use_fast_path) {
#if HAVE_COMPUTED_GOTO
    // The fast loop re-raises a runtime error it caught in its execBinaryOp
    // label block (VMDispatch.cpp's slow_dispatch_fallback), because a goto out
    // of a catch is illegal. Catch it here, where the same std::runtime_error
    // arm as the slow path below routes it through handleScriptThrow into the
    // script's `catch`.
    try {
      runDispatchFast(stop_frame_depth);
    } catch (const ScriptThrow &thrown) {
      ::havel::stdlib::notifyRuntimeError(thrown.value.toString());
      if (!handleScriptThrow(thrown.value)) {
        throw ScriptError(thrown.value, "Uncaught exception", "", 0, 0);
      }
    } catch (const std::runtime_error &e) {
      Value exceptionValue = Value::makeStringId(heap_.allocateString(e.what()).id);
      ::havel::stdlib::notifyRuntimeError(e.what());
      if (handleScriptThrow(exceptionValue)) {
        current_executing_fiber_ = saved_fiber_flag;
        goto slow_path;
      }
      rethrowHostError(e);
    }
    // If suspension was requested (indicated by last_suspension_reason_),
    // return immediately so caller can handle it
    if (g_sleep_trace) {
      // fprintf(stderr, "[SLEEPDBG] runDispatchLoop post-fast last=%d frames=%zu stop=%zu\n",
      // (int)last_suspension_reason_, frame_count_, stop_frame_depth);
    }
    if (last_suspension_reason_ != 0) {
      current_executing_fiber_ = saved_fiber_flag;
      return;
    }
    if (frame_count_ > stop_frame_depth && !exit_requested_.load()) {
      // runDispatchFast returned due to other reasons (complex opcode) — fall
      // through to slow path
      if (fast_tick_budget_ != 0 && fast_tick_consumed_ >= fast_tick_budget_) {
        // Tick budget expired: the fast loop returned at its periodic
        // checkpoint. Hand control back to the driver instead of falling
        // into the unbudgeted slow path (which would run the goroutine to
        // completion and wedge the pump on long-running bodies).
        current_executing_fiber_ = saved_fiber_flag;
        return;
      }
      goto slow_path;
    }
    current_executing_fiber_ = saved_fiber_flag;
    return;
#else
    // Persistent cross-entry counter (see runDispatchFast): a per-entry
    // reset loses the ops of entries that never cross a batch boundary.
    uint64_t &counter = dispatch_instr_counter_;
    while (frame_count_ > stop_frame_depth) {
      counter++;
      if ((counter & 8191) == 0) {
        // Same instruction accounting as the fast dispatch loop's
        // checkpoints (see slow_path below for why this matters for
        // redirect-heavy code).
        profiler_.recordInstructions(8192);
        // Same scheduler time-slice contract as the fast dispatch loop's
        // checkpoints: honor an armed tick budget so a long-running
        // goroutine hands control back to the driver (processGoroutines /
        // processGoroutinesInline) instead of running to completion.
        if (fast_tick_budget_ != 0) {
          fast_tick_consumed_ = counter;
          if (counter >= fast_tick_budget_) {
            current_executing_fiber_ = saved_fiber_flag;
            return;
          }
        }
        if (exit_requested_.load())
          break;
        maybeCollectGarbage();
        // Tier-2 background compiles drain here: a dispatch checkpoint has
        // no JIT frame live (gc_suspend_counter_ == 0 unless a JIT-called
        // re-entry is in progress), so compilation never overlaps with
        // executing compiled code. One compile per checkpoint bounds the
        // stall the hot loop pays.
        if (gc_suspend_counter_ == 0) {
          drainPendingTier2Compiles(1);
        }
        if (last_suspension_reason_ != 0) {
          // Suspension requested - return immediately so caller can handle it
          current_executing_fiber_ = saved_fiber_flag;
          return;
        }
        if (yield_callback_) {
          yield_callback_();
        }
        if (!pending_calls.empty()) {
          processPendingCalls();
          if (exit_requested_.load())
            break;
        }
      }

      size_t active_frame_idx = frame_count_ - 1;
      const auto *function = frame_arena_[active_frame_idx].function;
      const uint32_t ip = frame_arena_[active_frame_idx].ip;
      const size_t entry_frame_count = frame_count_;

      if (ip >= function->instructions.size()) {
        stack.push_back(nullptr);
        executeInstruction(Instruction{OpCode::RETURN});
        continue;
      }

      const auto &instruction = function->instructions[ip];

      try {
        // Slow loop advances ip AFTER executeInstruction, so the return
        // address for a coroutine resume inside this instruction is ip + 1.
        pending_call_return_ip_ = static_cast<int32_t>(ip) + 1;
        // Trace instruction if tracing is enabled
        if (trace_execution_) {
          fprintf(stderr, "[RDL-TRACE] About to call traceInstruction: ip=%zu\n", ip);
          traceInstruction(instruction, function, frame_count_ - 1, ip);
        }
        executeInstruction(instruction);
        // exit() host calls must stop the script immediately (see slow path).
        if ((instruction.opcode == OpCode::CALL || instruction.opcode == OpCode::CALL_DYN ||
             instruction.opcode == OpCode::CALL_SPREAD) &&
            exit_requested_.load()) {
          break;
        }
        // The switch-based executeInstruction (used by the slow dispatch
        // loop) does not propagate suspension_requested_ into last_suspension_*.
        // Host calls (e.g. sleep) set suspension_requested_ + suspension_reason_
        // but leave last_suspension_reason_ at 0, so the periodic check above
        // would never see the suspension and the goroutine runs to completion.
        // Propagate here so the next iteration's check returns to the caller.
        if (suspension_requested_) {
          last_suspension_reason_ = suspension_reason_;
          last_suspension_context_ = suspension_context_;
          suspension_requested_ = false;
          suspension_context_ = nullptr;
        }
      } catch (const ScriptThrow &thrown) {
        ::havel::stdlib::notifyRuntimeError(thrown.value.toString());
        if (!handleScriptThrow(thrown.value)) {
          std::string stackTrace = buildStackTrace(frame_count_);
          uint32_t line = 0, column = 0;
          if (frame_count_ > 0) {
            auto &frame = frame_arena_[frame_count_ - 1];
            if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
              const auto loc = nearestSourceLocation(*frame.function, frame.ip);
              line = loc.line;
              column = loc.column;
            }
          }
          std::string errorMsg = "Uncaught exception: " + toString(thrown.value);
          if (line > 0) {
            errorMsg += " at line " + std::to_string(line);
            if (column > 0)
              errorMsg += ":" + std::to_string(column);
          }
          throw ScriptError(thrown.value, errorMsg, stackTrace, line, column);
        }
        continue;
      } catch (const std::runtime_error &e) {
        std::string msg = e.what();
        if (frame_count_ > 0) {
          auto &frame = frame_arena_[frame_count_ - 1];
          if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
            const auto loc = nearestSourceLocation(*frame.function, frame.ip);
            if (loc.line > 0) {
              if (!loc.filename.empty()) {
                msg = ::havel::ErrorPrinter::formatErrorFromFile(
                    "Runtime Error", std::string(e.what()), loc.filename, (size_t)loc.line,
                    (size_t)loc.column, (size_t)loc.length);
              } else {
                msg += " at " + std::to_string(loc.line) + ":" + std::to_string(loc.column);
              }
            }
            current_executing_fiber_ = saved_fiber_flag;
          }
        }
        Value exceptionValue = Value::makeStringId(heap_.allocateString(msg).id);
        if (handleScriptThrow(exceptionValue))
          continue;
        throw std::runtime_error(msg);
      }

      if (debugger_attached_ && checkDebugBreak()) {
        if (debug_break_cb_)
          debug_break_cb_();
      }

      if (suspension_requested_)
        goto slow_path;

      if (frame_count_ > stop_frame_depth) {
        active_frame_idx = frame_count_ - 1;
        if (frame_count_ == entry_frame_count && frame_arena_[active_frame_idx].ip == ip) {
          frame_arena_[active_frame_idx].ip++;
        } else if (frame_count_ > entry_frame_count) {
          frame_arena_[entry_frame_count - 1].ip++;
        }
      }
    }
    current_executing_fiber_ = saved_fiber_flag;
    return;
#endif // HAVE_COMPUTED_GOTO
  }

slow_path:
  // Full dispatch loop with all checks (for
  // timer/profiling/tracing/scheduler/fiber modes)
  // Persistent cross-entry counter (see runDispatchFast): a per-entry
  // reset loses the ops of entries that never cross a batch boundary.
  uint64_t &fast_path_counter = dispatch_instr_counter_;
  while (frame_count_ > stop_frame_depth) {
    fast_path_counter++;
    if ((fast_path_counter & 4095) == 0) {
      // Instruction accounting: every op that lands here (via the
      // fast loop's slow_dispatch_fallback redirect, or because
      // profiling/tracing/timer mode never entered the fast loop) is
      // invisible to the profiler without this batch. Object-heavy code
      // (the self-hosted parser) redirects constantly, which is why the
      // profiler used to report ~1% of a parse's executed instructions.
      profiler_.recordInstructions(4096);
      // Honor an armed tick budget (same contract as the fast loop): a
      // goroutine that entered this path via the fast-loop redirect must
      // still be time-sliced, otherwise a long-running body (busy
      // async-task) spins here forever and the pump never returns.
      if (fast_tick_budget_ != 0) {
        fast_tick_consumed_ = fast_path_counter;
        if (fast_path_counter >= fast_tick_budget_) {
          current_executing_fiber_ = saved_fiber_flag;
          return;
        }
      }
      if (exit_requested_.load()) {
        break;
      }
      maybeCollectGarbage();
      // Tier-2 background compiles drain here (same no-live-JIT-frame
      // guarantee as the fast loop's checkpoint above).
      if (gc_suspend_counter_ == 0) {
        drainPendingTier2Compiles(1);
      }
      if (yield_callback_) {
        try {
          yield_callback_();
        } catch (const std::exception &e) {
        } catch (...) {
        }
      }
    }

    if (has_instruction_limit) {
      // Share the budget counter with the fast dispatch path: a script may
      // run both paths (the fast path redirects to the slow path for
      // complex opcodes), so each path counting into its own counter would
      // let the total work reach twice the configured budget.
      executed_instructions_++;
      if (executed_instructions_ > max_instructions_) {
        throw std::runtime_error("VM instruction limit exceeded (" +
                                 std::to_string(max_instructions_) + ") - possible infinite loop");
      }
    }

    if (has_timer) {
      instructions_since_timer_check_++;
      if (instructions_since_timer_check_ >= timer_check_interval_) {
        timer_check_func_();
        instructions_since_timer_check_ = 0;
      }
    }

    size_t active_frame_idx = frame_count_ - 1;

    const auto *function = frame_arena_[active_frame_idx].function;
    uint32_t ip = frame_arena_[active_frame_idx].ip;
    size_t entry_frame_count = frame_count_;

    if (ip >= function->instructions.size()) {
      stack.push_back(nullptr);
      executeInstruction(Instruction{OpCode::RETURN});
      continue;
    }

    const auto &instruction = function->instructions[ip];

    try {
      if (has_profiling) {
        opcode_counts_[static_cast<uint8_t>(instruction.opcode)]++;
        executed_instructions_++;
      }
      if (has_tracing && current_chunk) {
        traceInstruction(instruction, function, frame_count_ - 1, ip);
      }
      // Slow loop advances ip AFTER executeInstruction (see end of loop body),
      // so the return address for a coroutine resume inside this instruction
      // is ip + 1.
      pending_call_return_ip_ = static_cast<int32_t>(ip) + 1;
      executeInstruction(instruction);
      // exit() host calls must stop the script immediately, not on the next
      // 4096-instruction boundary: a short script would otherwise run to
      // completion before the launcher sees exit_requested_.
      if ((instruction.opcode == OpCode::CALL || instruction.opcode == OpCode::CALL_DYN ||
           instruction.opcode == OpCode::CALL_SPREAD) &&
          exit_requested_.load()) {
        break;
      }
      if ((fast_path_counter & 4095) == 0 && exit_requested_.load()) {
        break;
      }

      if (debugger_attached_ && checkDebugBreak()) {
        if (debug_break_cb_)
          debug_break_cb_();
      }

      if (last_suspension_reason_ != 0 && !suspension_requested_) {
        // A suspension already transferred into last_suspension_* (e.g. by a
        // nested runDispatchLoop inside a host function wrapper) must break
        // out to the caller immediately. Without this, the slow loop keeps
        // executing instructions while a sleep/etc. is pending.
        // CRITICAL: the slow path advances IP only at the end of the loop body
        // (below), NOT before/inside executeInstruction like the fast path's
        // op_default does. If we break without advancing IP, the suspended
        // goroutine resumes by re-executing the CALL that already consumed its
        // receiver/args, corrupting the stack ("stack underflow during
        // CALL_METHOD"). Mirror the normal IP-advance before breaking.
        // Only fire when suspension_requested_ was already consumed; if it is
        // still set, the suspension_requested_ block below handles it (with
        // its own IP-advance) instead.
        if (frame_count_ > stop_frame_depth) {
          if (frame_count_ == entry_frame_count && frame_arena_[frame_count_ - 1].ip == ip) {
            frame_arena_[frame_count_ - 1].ip++;
          } else if (frame_count_ > entry_frame_count) {
            frame_arena_[entry_frame_count - 1].ip++;
          }
        }
        if (g_sleep_trace) {
          fprintf(stderr, "[SLEEPDBG] slow_path propagate last=%d ctx=%p frames=%zu\n",
                  (int)last_suspension_reason_, last_suspension_context_, frame_count_);
        }
        break;
      }

      if (suspension_requested_) {
        if (g_sleep_trace) {
          // fprintf(stderr, "[SLEEPDBG] dispatch susp_reason=%d last_reason=%d frame_depth=%d\n",
          // (int)suspension_reason_, (int)last_suspension_reason_, (int)frame_count_);
        }
        // Call yield callback ONLY for explicit yields (time slice exhausted),
        // NOT for explicit suspensions (sleep, channel recv, etc.).
        // For suspensions, the goroutine will be properly suspended in the
        // scheduler and the event loop will wake it when ready.
        if (yield_callback_ &&
            suspension_reason_ != static_cast<uint8_t>(SuspensionReason::SLEEP)) {
          if (debugging::debug_io)
            ::havel::debug("[VM] Yield requested, calling yield_callback_");
          yield_callback_();
        } else if (suspension_reason_ == static_cast<uint8_t>(SuspensionReason::SLEEP)) {
          if (debugging::debug_io)
            ::havel::debug("[VM] Sleep suspension requested, not calling "
                           "yield_callback_ (will be woken by event loop)");
        }
        uint8_t reason = suspension_reason_;
        void *ctx = suspension_context_;
        suspension_requested_ = false;
        suspension_context_ = nullptr;
        if (reason == static_cast<uint8_t>(SuspensionReason::SLEEP)) {
          if (scheduler_ && current_executing_fiber_) {
            // In goroutine context: break out so processGoroutines
            // can set the deadline on the WaitHandle and suspend properly
            // Advance IP past the current instruction (result was already
            // pushed)
            if (frame_count_ > stop_frame_depth) {
              auto idx = frame_count_ - 1;
              if (frame_count_ == entry_frame_count && frame_arena_[idx].ip == ip) {
                frame_arena_[idx].ip++;
              } else if (frame_count_ > entry_frame_count) {
                frame_arena_[entry_frame_count - 1].ip++;
              }
            }
            last_suspension_reason_ = reason;
            last_suspension_context_ = ctx;
            break;
          }
          // Main fiber (non-goroutine): register with scheduler and return to
          // event loop so the sleep can be handled by the scheduler's
          // wakeSleepingGoroutines
          if (scheduler_ && current_executing_fiber_) {
            // Register this fiber as a suspended goroutine with the scheduler
            // Create a temporary goroutine wrapper for the main fiber
            auto *g = new Scheduler::Goroutine(scheduler_->nextGoroutineId(), "main-script",
                                               FiberPriority::NORMAL);
            main_script_goroutine_id_ = g->id;
            g->fiber = current_executing_fiber_;
            g->state = Scheduler::GoroutineState::Suspended;
            g->suspension_reason.store(Scheduler::SuspensionReason::SleepWait,
                                       std::memory_order_release);
            g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
            g->wait_handle.deadline = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(reinterpret_cast<intptr_t>(ctx));
            scheduler_->registerGoroutine(g);
            // Save suspension info so we can resume later
            last_suspension_reason_ = reason;
            last_suspension_context_ = ctx;
            break;
          }
          // No scheduler available: fallback to inline blocking sleep with
          // event processing
          int64_t ms = reinterpret_cast<intptr_t>(ctx);
          if (ms > 0) {
            const int CHUNK = 10;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
            while (std::chrono::steady_clock::now() < deadline) {
              if (exit_requested_.load())
                break;
              processPendingEvents();
              if (yield_callback_) {
                yield_callback_();
              }
              auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                  deadline - std::chrono::steady_clock::now());
              auto chunk = std::min(static_cast<int>(remaining.count()), CHUNK);
              if (chunk > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
            }
          }
        } else {
          // Non-SLEEP suspension (thread join, channel recv, await, etc.)
          // Save suspension info for processGoroutines to read, then break
          // Advance IP past the current instruction (result was already pushed)
          if (frame_count_ > stop_frame_depth) {
            auto idx = frame_count_ - 1;
            if (frame_count_ == entry_frame_count && frame_arena_[idx].ip == ip) {
              frame_arena_[idx].ip++;
            } else if (frame_count_ > entry_frame_count) {
              frame_arena_[entry_frame_count - 1].ip++;
            }
          }
          last_suspension_reason_ = reason;
          last_suspension_context_ = ctx;
          break;
        }
      }

      // Fiber-suspending host call: the CALL pushed a Pending marker.
      // Park the current goroutine on the token and break with the
      // slow-path IP advance (mirrors the propagate-block convention so
      // the suspended goroutine resumes at the instruction AFTER the
      // CALL). parkIfPendingCallResult sets last_suspension_reason_
      // (AWAIT) for the outer runner to consume.
      if (parkIfPendingCallResult()) {
        if (frame_count_ > stop_frame_depth) {
          auto idx = frame_count_ - 1;
          if (frame_count_ == entry_frame_count && frame_arena_[idx].ip == ip) {
            frame_arena_[idx].ip++;
          } else if (frame_count_ > entry_frame_count) {
            frame_arena_[entry_frame_count - 1].ip++;
          }
        }
        break;
      }
    } catch (const ScriptThrow &thrown) {
      ::havel::stdlib::notifyRuntimeError(thrown.value.toString());
      if (!handleScriptThrow(thrown.value)) {
        // Build stack trace for uncaught exception
        std::string stackTrace = buildStackTrace(frame_count_);

        // Get line number from current instruction
        uint32_t line = 0;
        uint32_t column = 0;
        if (frame_count_ > 0) {
          auto &frame = frame_arena_[frame_count_ - 1];
          if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
            const auto loc = nearestSourceLocation(*frame.function, frame.ip);
            line = loc.line;
            column = loc.column;
          }
        }

        std::string errorMsg = "Uncaught exception: " + toString(thrown.value);
        if (line > 0) {
          errorMsg += " at line " + std::to_string(line);
          if (column > 0) {
            errorMsg += ":" + std::to_string(column);
          }
        }

        throw ScriptError(thrown.value, errorMsg, stackTrace, line, column);
      }
      continue;
    } catch (const std::runtime_error &e) {
      // Convert runtime errors to script exceptions so they can be caught
      // by script-level try/catch blocks
      std::string msg = e.what();
      if (frame_count_ > 0) {
        auto &frame = frame_arena_[frame_count_ - 1];
        if (frame.function && frame.ip < frame.function->instruction_locations.size()) {
          const auto loc = nearestSourceLocation(*frame.function, frame.ip);
          if (loc.line > 0) {
            if (!loc.filename.empty()) {
              msg = ::havel::ErrorPrinter::formatErrorFromFile(
                  "Runtime Error", std::string(e.what()), loc.filename, (size_t)loc.line,
                  (size_t)loc.column, (size_t)loc.length);
            } else {
              msg += " at " + std::to_string(loc.line) + ":" + std::to_string(loc.column);
            }
          }
        }
      }
      // Try to handle as script exception first
      Value exceptionValue = Value::makeStringId(heap_.allocateString(msg).id);
      if (handleScriptThrow(exceptionValue)) {
        continue; // Exception was caught by script-level handler
      }
      // No script handler found - treat as uncaught runtime error
      throw std::runtime_error(msg);
    }

    processPendingCalls();
    if (exit_requested_.load()) {
      break;
    }

    // CRITICAL: Re-fetch frame AFTER executeInstruction (vector may have
    // reallocated). Only increment IP if the frame count didn't change
    // (no CALL/RETURN) and the instruction didn't modify IP itself.
    if (frame_count_ > stop_frame_depth) {
      active_frame_idx = frame_count_ - 1;
      if (frame_count_ == entry_frame_count && frame_arena_[active_frame_idx].ip == ip) {
        frame_arena_[active_frame_idx].ip++;
      } else if (frame_count_ > entry_frame_count) {
        frame_arena_[entry_frame_count - 1].ip++;
      }
    }
  }
}

bool VM::handleScriptThrow(const Value &value) {
  profiler_.recordThrow();
  has_current_exception_ = true;
  current_exception_ = value;

  // Exception breakpoint: break on throw
  if (debugger_attached_ && debug_break_on_throw_) {
    if (debug_break_cb_)
      debug_break_cb_();
  }

  while (frame_count_ > 0) {
    auto &frame = frame_arena_[frame_count_ - 1];
    // Defensive check: ensure frame is valid
    if (!frame.function) {
      frame_count_--;
      continue;
    }
    if (!frame.try_stack.empty()) {
      const auto handler = frame.try_stack.back();
      frame.try_stack.pop_back();

      // Defensive check: ensure stack_depth is not larger than current stack
      // If it is, something went wrong - reset to empty stack
      size_t target_depth = handler.stack_depth;
      if (target_depth > stack.size()) {
        target_depth = 0; // Reset to empty if corrupted
      }
      while (stack.size() > target_depth) {
        stack.pop_back();
      }

      // Jump to catch block (finally is compiled into the catch block if it
      // exists)
      frame.ip = handler.catch_ip;
      // Run deferred closures for this frame before resuming at catch
      auto deferred_copy = frame.defer_stack;
      frame.defer_stack.clear();
      while (!deferred_copy.empty()) {
        Value defer_fn = deferred_copy.back();
        deferred_copy.pop_back();
        if (defer_fn.isClosureId() || defer_fn.isFunctionObjId() || defer_fn.isHostFuncId()) {
          try {
            callFunction(defer_fn, {});
          } catch (...) {
            // Swallow exceptions in deferred code during exception unwinding
          }
        }
      }
      return true;
    }

    auto finished = frame;
    // Run deferred closures for this unwound frame
    auto deferred_copy = finished.defer_stack;
    finished.defer_stack.clear();
    while (!deferred_copy.empty()) {
      Value defer_fn = deferred_copy.back();
      deferred_copy.pop_back();
      if (defer_fn.isClosureId() || defer_fn.isFunctionObjId() || defer_fn.isHostFuncId()) {
        try {
          callFunction(defer_fn, {});
        } catch (...) {
          // Swallow exceptions in deferred code during exception unwinding
        }
      }
    }
    frame_count_--;

    closeFrameUpvalues(static_cast<uint32_t>(finished.locals_base),
                       static_cast<uint32_t>(locals.size()));
    if (locals.size() >= finished.locals_base) {
      locals.resize(finished.locals_base);
    }
  }

  // No handler found - exception is uncaught
  if (debugger_attached_ && debug_break_on_uncaught_) {
    if (debug_break_cb_)
      debug_break_cb_();
  }
  return false;
}

// Source location of the innermost EXECUTING instruction, formatted
// "file:line:col" (or "line:col" when the chunk has no filename).
//
// Host-side failures - VMApi::setField, config.set, a host function that
// walks a script-supplied object - are raised from C++ with no Instruction
// in scope, so they could not use COMPILER_THROW_AT. They therefore
// reported a bare message with no call site, and every reproduction then
// started with an hour of guessing which assignment failed. This walks the
// innermost live frame and reads the instruction at its ip, so the same
// information is available from anywhere the VM is reachable.
//
// Empty when nothing is executing (startup module hydration, or a call from
// an embedder with no VM frame): callers must treat "no location" as a
// normal outcome, not an error.
std::string VM::currentSourceLocation() const {
  const BytecodeChunk *chunk = nullptr;
  const BytecodeFunction *fn = nullptr;
  size_t ip = 0;

  if (frame_count_ > 0) {
    const CallFrame &frame = frame_arena_[frame_count_ - 1];
    chunk = frame.chunk;
    fn = frame.function;
    ip = frame.ip;
  }
  if (!chunk) {
    chunk = current_chunk ? current_chunk : main_chunk_.get();
  }
  if (!chunk) {
    return {};
  }
  if (!fn) {
    // No live function on the frame: the top-level body of the chunk.
    fn = chunk->getFunction(0);
  }
  if (!fn || ip >= fn->instructions.size()) {
    return {};
  }
  const auto &loc = fn->instructions[ip].location;
  if (!loc.has_value() || loc->line == 0) {
    return {};
  }
  if (!loc->filename.empty()) {
    return loc->filename + ":" + std::to_string(loc->line) + ":" +
           std::to_string(loc->column);
  }
  return std::to_string(loc->line) + ":" + std::to_string(loc->column);
}

// Re-raise a host-side exception with its call site and executing context
// attached.
//
// A host function can only fail with whatever C++ hands it: a
// std::system_error from a std::thread or filesystem call, or a
// std::runtime_error built from strerror(). Both arrive here as a BARE
// message - "Invalid argument", "No such file or directory" - and the
// interpreter's catch blocks used to re-throw e.what() verbatim. The
// launcher then printed exactly that string, with no file, no line and no
// module, and a reproduction had to start from a grep. This is the same
// treatment the OBJECT_SET handler and VMApi::setField already apply, in
// one place so every re-throw gets it.
//
// Contributors that already attached their own context are left alone:
// COMPILER_THROW_AT and VMApi::setField write " at file:line" themselves,
// so the suffix is only appended when the message does not already carry
// it, and appending twice never happens.
void VM::rethrowHostError(const std::exception &e) const {
  std::string msg = e.what();

  const std::string location = currentSourceLocation();
  if (!location.empty() && msg.find(" at " + location) == std::string::npos) {
    msg += " at " + location;
  }
  const std::string moduleName = currentModuleName();
  if (!moduleName.empty() &&
      msg.find(" in module " + moduleName) == std::string::npos) {
    msg += " in module " + moduleName;
  }
  if (exitRequested() &&
      msg.find("(vm exit in progress)") == std::string::npos) {
    msg += " (vm exit in progress)";
  }
  throw std::runtime_error(msg);
}

std::string VM::buildStackTrace(size_t frame_count) const {
  std::string trace;
  if (frame_count == 0) {
    return trace;
  }

  trace = "Stack trace:\n";
  for (size_t i = 0; i < frame_count; ++i) {
    const auto &frame = frame_arena_[i];
    if (!frame.function) {
      continue;
    }

    // Get function name if available
    std::string funcName = "<anonymous>";
    if (!frame.function->name.empty()) {
      funcName = frame.function->name;
    }

    // Get line/column from instruction location
    uint32_t line = 0;
    uint32_t column = 0;
    if (frame.ip < frame.function->instruction_locations.size()) {
      const auto &loc = frame.function->instruction_locations[frame.ip];
      line = loc.line;
      column = loc.column;
    }

    trace += "  at " + funcName;
    if (line > 0) {
      trace += " (line " + std::to_string(line);
      if (column > 0) {
        trace += ":" + std::to_string(column);
      }
      trace += ")";
    }
    trace += "\n";
  }

  return trace;
}

Value VM::call(const Value &callee_value, const std::vector<Value> &args) {
  std::lock_guard<std::recursive_mutex> lock(execution_mutex_);
  if (!current_chunk) {
    COMPILER_THROW("VM::call requires an active bytecode chunk (run execute first)");
  }

  const size_t base_depth = frame_count_;

  const auto saved_stack = stack;
  const auto saved_locals = locals;
  const BytecodeChunk *base_chunk = current_chunk;
  const auto saved_upvalues = open_upvalues;
  const uint32_t saved_when_watcher = current_when_watcher_id_;
  const uint32_t saved_coroutine = current_coroutine_id_;

  doCall(callee_value, args);
  // A host function's nested dispatch (class.new -> init, when-watchers,
  // finalizers, ...) is not a time-slice point: the goroutine tick budget
  // expiring mid-callee here returns with the callee's frame still live
  // above a C++ host frame no driver can resume. The caller then pops a
  // mid-frame operand as the "return value", pushes its real result into
  // the live frame's operand region, and the resumed callee's RETURN
  // truncates that result away - observed as `c = Counter()` storing the
  // init's int-0 return instead of the instance
  // (scripts/smoke/test_issue_orc_object_get_autocall.hv).
  //
  // Disarm the budget for the nested loop so the callee runs to
  // completion. Tick budgets are approximate by design (8192-instruction
  // checkpoints, documented overshoot in dispatchTick); the global
  // dispatch counter keeps incrementing, so the outer armed loop still
  // expires at its very next checkpoint and time-slicing is preserved.
  // The pump's own beginFastTick/endFastTick pairs inside
  // periodicYieldCheck stay balanced within this window.
  const uint64_t saved_tick_budget = fast_tick_budget_;
  fast_tick_budget_ = 0;
  try {
    runDispatchLoop(base_depth);
  } catch (...) {
    fast_tick_budget_ = saved_tick_budget;
    stack = saved_stack;
    locals = saved_locals;
    frame_count_ = base_depth;
    current_chunk = base_chunk;
    open_upvalues = saved_upvalues;
    current_when_watcher_id_ = saved_when_watcher;
    current_coroutine_id_ = saved_coroutine;
    suspension_requested_ = false;
    suspension_reason_ = 0;
    suspension_context_ = nullptr;
    last_suspension_reason_ = 0;
    last_suspension_context_ = nullptr;
    throw;
  }
  fast_tick_budget_ = saved_tick_budget;

  if (stack.empty()) {
    return nullptr;
  }
  Value result = stack.back();
  stack.pop_back();
  return result;
}

// Pack variadic arguments into an array for functions with variadic parameters.
// Must be called before any early returns (JIT, generator, coroutine, host
// func, interpreter).
void VM::packVariadicArgs(std::vector<Value> &args, const BytecodeFunction *callee) {
  if (!callee || callee->variadic_param_index == UINT32_MAX) {
    return; // Not a variadic function
  }

  // Pack args from variadic_param_index onwards into an array
  // Even if no variadic args provided, create empty array
  auto arrRef = heap_.allocateArray();
  auto *arr = heap_.array(arrRef.id);
  for (size_t i = callee->variadic_param_index; i < args.size(); ++i) {
    arr->push_back(std::move(args[i]));
  }
  // Resize args to keep only up to variadic_param_index, then add the packed
  // array
  args.resize(callee->variadic_param_index);
  args.push_back(Value::makeArrayId(arrRef.id));
}

void VM::setDebugMode(bool enabled) {
  debug_mode = enabled;
}

const BytecodeFunction *VM::resolveFunctionFromId(uint32_t function_index) const {
  const BytecodeChunk *chunk = current_chunk;
  if (chunk && chunk->getFunction(function_index))
    return chunk->getFunction(function_index);
  if (main_chunk_ && main_chunk_->getFunction(function_index))
    return main_chunk_->getFunction(function_index);
  for (auto &pc : persistent_chunks_) {
    if (pc && pc->getFunction(function_index))
      return pc->getFunction(function_index);
  }
  for (auto &[_, mc] : module_chunks_) {
    if (mc && mc->getFunction(function_index))
      return mc->getFunction(function_index);
  }
  return nullptr;
}

void VM::doCall(Value callee_value, std::vector<Value> args) {
  tail_call_depth_ = 0;
  // Consume any stashed return address (set by dispatch sites immediately
  // before executeInstruction). Clearing unconditionally here prevents a
  // stale value from a previous opcode leaking into indirect doCall callers.
  int32_t stashed_return_ip_ = pending_call_return_ip_;
  pending_call_return_ip_ = -1;
  if (g_sleep_trace) {
    // fprintf(stderr, "[SLEEPDBG] doCall enter hf=%d fn=%d cl=%d suspend_req=%d\n",
    // (int)callee_value.isHostFuncId(), (int)callee_value.isFunctionObjId(),
    // (int)callee_value.isClosureId(), (int)suspension_requested_);
  }

  // Handle host function call directly
  if (callee_value.isHostFuncId()) {
    uint32_t host_func_idx = callee_value.asHostFuncId();
    if (host_func_idx < host_function_names_.size()) {
      const std::string &hfname = host_function_names_[host_func_idx];
    }
    if (host_func_idx >= host_function_names_.size()) {
      COMPILER_THROW("Host function index out of range: " + std::to_string(host_func_idx));
    }
    const std::string &name = host_function_names_[host_func_idx];
    auto it = host_functions.find(name);
    if (it == host_functions.end()) {
      COMPILER_THROW("Host function not found: " + name);
    }
    gc_suspend_counter_++;
    Value result = it->second(args);
    gc_suspend_counter_--;
    if (budget_unwind_no_result_) {
      // The host function was a module wrapper that unwound because the tick
      // budget expired with its wrapped frame still live (see the wrappers in
      // deepWrapModuleFunctions). Do not push the placeholder: the wrapped
      // frame is on the saved fiber and will push its real result when it
      // resumes and returns. Pushing here lands on top of that frame's live
      // operand stack and the resume consumes it as an operand.
      budget_unwind_no_result_ = false;
      return;
    }
    pushStack(result);
    maybeCollectGarbage();

    // Check for suspension request after host function returns
    if (suspension_requested_) {
      if (g_sleep_trace) {
        // fprintf(stderr, "[SLEEPDBG] doCall host %s susp propagated\n", name.c_str());
      }
      // Propagate into last_suspension_* so the caller (scheduler) reads the
      // correct reason. Previously this only invoked yield_callback_, which
      // re-entered the scheduler inline and clobbered the active suspension
      // state (other goroutines also set suspension_requested_), so main's
      // sleep suspend was lost and execution ran to completion.
      last_suspension_reason_ = suspension_reason_;
      last_suspension_context_ = suspension_context_;
    }
    return;
  }

  if (frame_count_ >= max_call_depth_) {
    COMPILER_THROW("Stack overflow: maximum call depth " + std::to_string(max_call_depth_) +
                   " reached");
  }

  // Handle coroutine resume
  if (callee_value.isCoroutineId()) {
    uint32_t coId = callee_value.asCoroutineId();
    auto *co = heap_.coroutine(coId);
    if (!co) {
      COMPILER_THROW("Coroutine not found: " + std::to_string(coId));
    }
    if (co->state == GCHeap::Coroutine::Done) {
      pushStack(Value::makeNull());
      return;
    }

    {
      GCHeap::CallerFrame cf;
      cf.coroutine_id = current_coroutine_id_;
      cf.frame_count = frame_count_;
      // Dispatch sites stash the true return address before executeInstruction
      // (fast path pre-increments ip; slow loop does not). Fall back to the
      // legacy slow-loop computation for direct doCall callers.
      if (stashed_return_ip_ >= 0) {
        cf.ip = static_cast<uint32_t>(stashed_return_ip_);
      } else {
        // C-API coroutine resumes have no interpreter caller frame.
        cf.ip = frame_count_ > 0 ? currentFrame().ip + 1 : 0;
      }
      cf.locals = locals;
      {
        std::vector<Value> tmp;
        while (!stack.empty()) {
          tmp.push_back(stack.back());
          stack.pop_back();
        }
        for (auto it = tmp.rbegin(); it != tmp.rend(); ++it) {
          cf.stack.push_back(*it);
        }
      }
      co->caller_stack.push_back(std::move(cf));
    }
    current_coroutine_id_ = coId;

    const auto *co_chunk = co->chunk ? co->chunk : current_chunk;
    const auto *func = co_chunk ? co_chunk->getFunction(co->function_index) : nullptr;
    if (!func) {
      COMPILER_THROW("Function not found for coroutine");
    }

    locals = co->locals;

    immutable_locals_.clear();

    size_t coroutine_stack_depth = stack.size();
    if (frame_arena_.size() <= frame_count_) {
      frame_arena_.push_back(
          CallFrame{func, co_chunk, co->ip, 0, co->closure_id, false, {}, {}, 0, {}});
    } else {
      frame_arena_[frame_count_] =
          CallFrame{func, co_chunk, co->ip, 0, co->closure_id, false, {}, {}, 0, {}};
    }
    frame_arena_[frame_count_].stack_depth = coroutine_stack_depth;
    frame_count_++;

    co->state = GCHeap::Coroutine::Runnable;
    return;
  }

  uint32_t function_index = 0;
  uint32_t closure_id = 0;
  const BytecodeChunk *resolve_chunk = current_chunk;
  std::shared_ptr<BytecodeChunk> resolve_chunk_ref;
  std::shared_ptr<std::unordered_map<std::string, Value>> closure_globals;
  if (callee_value.isFunctionObjId()) {
    function_index = callee_value.asFunctionObjId();
    if (resolve_chunk && !resolve_chunk->getFunction(function_index)) {
      if (main_chunk_ && main_chunk_->getFunction(function_index)) {
        resolve_chunk = main_chunk_.get();
        resolve_chunk_ref = main_chunk_;
      } else {
        for (auto &pc : persistent_chunks_) {
          if (pc && pc->getFunction(function_index)) {
            resolve_chunk = pc.get();
            resolve_chunk_ref = pc;
            break;
          }
        }
      }
      if (!resolve_chunk->getFunction(function_index)) {
        for (auto &[_, mc] : module_chunks_) {
          if (mc && mc->getFunction(function_index)) {
            resolve_chunk = mc.get();
            resolve_chunk_ref = mc;
            break;
          }
        }
      }
    }
    // Create a closure for FunctionObjId to capture module globals.
    // Reuse the calling frame's module_globals pointer (if set) so any
    // ::global writes made by the callee write back into the same dict
    // the caller observes. Without this, calling nested fns that have no
    // upvalues (via LOAD_CONST fn[i] emitted by ByteCompiler) would
    // silently drop STORE_GLOBAL writeback because the temporary closure
    // had module_globals=nullptr.
    std::shared_ptr<std::unordered_map<std::string, Value>> foid_globals;
    uint32_t parent_cid = 0;
    if (frame_count_ > 0) {
      parent_cid = currentFrame().closure_id;
    }
    if (parent_cid != 0) {
      auto *pclosure = heap_.closure(parent_cid);
      if (pclosure && pclosure->module_globals) {
        foid_globals = pclosure->module_globals;
      }
    }
    if (resolve_chunk && resolve_chunk->getFunction(function_index)) {
      // Memoized temp closure: the identity of these synthesized closures
      // is (function_index, parent module_globals pointer) - see
      // foid_closure_memo_. First call allocates; every later call with the
      // same parent context reuses it. GC keeps the RuntimeClosure alive
      // like any other (the memo holds the id, and the closure table owns
      // the entry).
      const uint64_t memo_key = foidMemoKey(function_index, foid_globals.get());
      uint32_t memo_cid = 0;
      auto mit = foid_closure_memo_.find(memo_key);
      if (mit != foid_closure_memo_.end()) {
        memo_cid = mit->second;
        if (heap_.closure(memo_cid)) {
          closure_id = memo_cid;
        } else {
          // GC swept it (closure became unreachable through normal
          // channels): fall through and re-allocate below.
          foid_closure_memo_.erase(memo_key);
          memo_cid = 0;
        }
      }
      if (closure_id == 0) {
        auto closureRef =
            heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = function_index,
                                                         .chunk_index = 0,
                                                         .chunk = resolve_chunk,
                                                         .chunk_ref = resolve_chunk_ref,
                                                         .module_globals = foid_globals,
                                                         .upvalues = {}});
        closure_id = closureRef.id;
        foid_closure_memo_[memo_key] = closure_id;
      }
    }
  } else if (callee_value.isClosureId()) {
    closure_id = callee_value.asClosureId();
    auto *closure = heap_.closure(closure_id);
    if (!closure) {
      COMPILER_THROW("Closure not found for call (id=" + std::to_string(closure_id) + ")");
    }
    function_index = closure->function_index;
    if (closure->chunk) {
      resolve_chunk = closure->chunk;
    }
    closure_globals = closureModuleGlobals(closure);
  } else {
    // Class prototypes are constructors: calling a class object builds an instance.
    if (callee_value.isObjectId()) {
      auto *obj = heap_.object(callee_value.asObjectId());
      if (obj) {
        auto *isClassVal = obj->get("__is_class");
        if (isClassVal && isClassVal->isBool() && isClassVal->asBool()) {
          std::vector<Value> ctorArgs;
          ctorArgs.reserve(args.size() + 1);
          ctorArgs.push_back(callee_value);
          for (const auto &a : args)
            ctorArgs.push_back(a);
          doCall(Value::makeHostFuncId(getHostFunctionIndex("class.new")), ctorArgs);
          return;
        }
      }
    }
    // Debug: identify what type the value actually is
    std::string typeInfo = "unknown";
    if (callee_value.isNull())
      typeInfo = "null";
    else if (callee_value.isInt())
      typeInfo = "int";
    else if (callee_value.isDouble())
      typeInfo = "double";
    else if (callee_value.isBool())
      typeInfo = "bool";
    else if (callee_value.isStringValId()) {
      typeInfo = current_chunk ? std::string("string_val_id='") +
                                     current_chunk->getString(callee_value.asStringValId()) + "'"
                               : std::string("string_val_id=<") +
                                     std::to_string(callee_value.asStringValId()) + ">";
    } else if (callee_value.isStringId()) {
      auto *sp = heap_.string(callee_value.asStringId());
      typeInfo = sp ? std::string("string_id='") + *sp + "'"
                    : std::string("string_id=<") + std::to_string(callee_value.asStringId()) + ">";
    } else if (callee_value.isObjectId())
      typeInfo = "object_id";
    else if (callee_value.isArrayId())
      typeInfo = "array_id";
    else if (callee_value.isHostFuncId())
      typeInfo = "host_func_id";
    else if (callee_value.isFunctionObjId())
      typeInfo = "function_obj_id";
    else if (callee_value.isClosureId())
      typeInfo = "closure_id (unexpected)";
    else if (callee_value.isCoroutineId())
      typeInfo = "coroutine_id (should have been caught)";

    // Fallback: if the value is a malformed boxed value with tag 0 (DOUBLE in
    // QNaN space), try to interpret the payload as a function index
    const uint64_t raw = callee_value.rawBits();
    bool recovered = false;
    if ((raw & 0x7FF8000000000000ULL) == 0x7FF8000000000000ULL && // isBoxed
        (raw & 0x0007000000000000ULL) == 0) {                     // primary tag == 0
      uint32_t fn_index = static_cast<uint32_t>(raw & 0x0000FFFFFFFFFFFFULL);
      const BytecodeChunk *found_chunk = nullptr;
      if (resolve_chunk && resolve_chunk->getFunction(fn_index)) {
        found_chunk = resolve_chunk;
      } else if (main_chunk_ && main_chunk_->getFunction(fn_index)) {
        found_chunk = main_chunk_.get();
      } else {
        for (auto &pc : persistent_chunks_) {
          if (pc && pc->getFunction(fn_index)) {
            found_chunk = pc.get();
            break;
          }
        }
        if (!found_chunk) {
          for (auto &[_, mc] : module_chunks_) {
            if (mc && mc->getFunction(fn_index)) {
              found_chunk = mc.get();
              break;
            }
          }
        }
      }
      if (found_chunk) {
        function_index = fn_index;
        resolve_chunk = found_chunk;
        typeInfo = "function_obj_id (recovered from malformed)";
        recovered = true;
      }
    }

    if (!recovered) {
      // Dump call stack for debugging
      std::string frameInfo;
      for (int fi = static_cast<int>(frame_count_) - 1;
           fi >= 0 && fi >= static_cast<int>(frame_count_) - 8; --fi) {
        auto &fr = frame_arena_[fi];
        std::string fname = fr.function ? fr.function->name : "<anon>";
        frameInfo +=
            "  frame[" + std::to_string(fi) + "] " + fname + " ip=" + std::to_string(fr.ip) + "\n";
      }
      // Dump instructions around the failing IP
      std::string instrInfo;
      auto &cf = currentFrame();
      if (cf.function && cf.ip < cf.function->instructions.size()) {
        uint32_t start = cf.ip > 15 ? cf.ip - 15 : 0;
        uint32_t end = std::min(cf.function->instructions.size(), static_cast<size_t>(cf.ip + 5));
        for (uint32_t ii = start; ii < end; ++ii) {
          auto &inst = cf.function->instructions[ii];
          std::string marker = (ii == cf.ip) ? " >>> " : "     ";
          instrInfo +=
              marker + std::to_string(ii) + ": op=" + std::to_string(static_cast<int>(inst.opcode));
          for (size_t oi = 0; oi < inst.operands.size(); ++oi) {
            instrInfo += " op" + std::to_string(oi) + "=";
            if (inst.operands[oi].isStringValId() && resolve_chunk) {
              instrInfo += "'" + resolve_chunk->getString(inst.operands[oi].asStringValId()) + "'";
            } else {
              instrInfo += inst.operands[oi].toString();
            }
          }
          instrInfo += "\n";
        }
      }
      COMPILER_THROW("CALL expects function or closure as callee (got " + typeInfo +
                     ") [callee_bits=" + std::to_string(callee_value.rawBits()) +
                     ", ip=" + std::to_string(currentFrame().ip) + "]\nCall stack:\n" + frameInfo +
                     "Instructions:\n" + instrInfo);
    }
  }

  if (!resolve_chunk) {
    COMPILER_THROW("No chunk available for function call");
  }

  const auto *callee = resolve_chunk->getFunction(function_index);
  if (!callee) {
    COMPILER_THROW("Function index not found: " + std::to_string(function_index));
  }
  // Materialize chunk-relative StringValIds in arguments when the call
  // crosses a chunk boundary. A StringValId indexes the string table of the
  // chunk that created it; once the value flows into a callee frame running
  // another module's chunk, any lazy resolution there (json.stringify
  // walking an object, string ops, wrapper re-materialization) indexes the
  // WRONG table. Observed: an /api/status handler (main chunk) built
  // {status: "online", ...} and passed it to a webserver-module closure;
  // json.stringify's module wrapper then materialized the object against
  // the WEBSERVER table and the fields became ".css"/".html". Do it here,
  // while current_chunk is still the CALLER's chunk — the chunk that owns
  // the args' StringValIds — and pin the args first: materialization
  // allocates, and these args live only in this C++ vector, invisible to
  // the GC root scan (same gap as the module wrappers).
  if (resolve_chunk && current_chunk && resolve_chunk != current_chunk) {
    bool args_need_materialize = false;
    for (const auto &a : args) {
      if (a.isStringValId() || a.isObjectId() || a.isArrayId()) {
        args_need_materialize = true;
        break;
      }
    }
    if (args_need_materialize) {
      std::vector<GCRoot> argRoots;
      argRoots.reserve(args.size());
      for (const auto &a : args) {
        argRoots.emplace_back(*this, a);
      }
      for (auto &a : args) {
        a = deepMaterializeStrings(a, current_chunk);
      }
    }
  }
  // Pack variadic args for variadic functions
  packVariadicArgs(args, callee);

  callee->execution_count++;
  profiler_.recordFunctionCall(resolve_chunk ? resolve_chunk->getFunctionIndex(callee) : 0);
  if (callee->execution_count == 1000 && hot_func_cb_ && !debugger_attached_) {
    hot_func_cb_(*callee);
  }
  // Invocation-driven tiering (TODO #25).
  maybeTierUp(*callee, callee->execution_count, "invocation");

  // HAVEL_TRACE_CALLS=1: log every doCall (name + argc) right before the
  // JIT/interpreter split, so interpreted and tiered runs can be diffed
  // instruction-by-instruction at the call level. HAVEL_TRACE_CALLS=2 also
  // logs the raw argument words. Env-gated diagnostic.
  if (const char *tc_env = std::getenv("HAVEL_TRACE_CALLS");
      tc_env && (tc_env[0] == '1' || tc_env[0] == '2')) {
    std::fprintf(stderr, "[call] %s argc=%zu jit=%d closure=%u", callee->name.c_str(), args.size(),
                 callee->jit_compiled ? 1 : 0, closure_id);
    if (tc_env[0] == '2') {
      for (const auto &a : args)
        std::fprintf(stderr, " 0x%llx", static_cast<unsigned long long>(a.rawBits()));
    }
    std::fprintf(stderr, "\n");
  }

  if (trace_execution_) {
    // fprintf(stderr, "[DOCALL-DEBUG] name=%s jit_compiled=%d jit_compiler_=%p closure_id=%u
    // is_fn_obj=%d is_closure=%d\n", callee->name.c_str(), (int)callee->jit_compiled,
    // jit_compiler_.get(), closure_id, (int)callee_value.isFunctionObjId(),
    // (int)callee_value.isClosureId()); fflush(stderr);
  }
  if (callee->jit_compiled && backend_ && !debugger_attached_) {
    uint32_t prev_jit_closure = setJITActiveClosurePublic(closure_id);
    // Compiled-module-function call context, mirroring the interpreter's
    // frame setup below: swap the ambient globals snapshot when the callee
    // carries module_globals, and push a synthetic CallFrame so
    // currentFrame() during the compiled body names the CALLEE (its
    // closure_id and chunk drive the Runtime-ABI global bridges: without
    // the frame, writes from __main__-called module functions persisted
    // against the caller's closure_id 0 and never reached the module
    // sidecar - the self-hosted parser's BP_TABLE diverged exactly this
    // way). The frame also carries locals slots for parameters so
    // upvalue bridges can address the activation record.
    bool jit_owns_globals = installModuleGlobals(closure_globals);
    const size_t jit_locals_base = locals.size();
    const size_t jit_needed = std::max(callee->local_count, callee->param_count);
    locals.resize(jit_locals_base + jit_needed, nullptr);
    for (size_t i = 0; i < args.size() && i < jit_needed; ++i) {
      locals[jit_locals_base + i] = args[i];
    }
    const size_t jit_stack_depth = stack.size();
    {
      CallFrame cf;
      cf.function = callee;
      cf.chunk = resolve_chunk;
      cf.ip = 0;
      cf.locals_base = jit_locals_base;
      cf.closure_id = closure_id;
      cf.owns_globals = jit_owns_globals;
      cf.stack_depth = static_cast<uint32_t>(jit_stack_depth);
      if (frame_arena_.size() <= frame_count_) {
        frame_arena_.push_back(std::move(cf));
      } else {
        frame_arena_[frame_count_] = std::move(cf);
      }
      frame_count_++;
    }
    const size_t jit_frame_base = frame_count_; // 1 past the pushed frame
    // JIT-compiled body runs without the dispatch loop, so current_chunk
    // must be swapped here like the interpreter path does (below): the
    // Runtime-ABI bridges (havel_vm_call_method string ids,
    // havel_vm_closure_new function indices) resolve chunk-relative ids
    // via getCurrentChunk(). Without the swap they resolve against the
    // CALLER's chunk: JIT-compiled scopeResolveUpvalue's bc.add_upvalue_to
    // looked up the method name in a foreign chunk, got an empty string,
    // and silently returned null - the emitted skipLoop closure carried
    // zero upvalue descriptors and LOAD_UPVALUE threw "index out of range".
    const BytecodeChunk *prev_chunk = current_chunk;
    current_chunk = resolve_chunk;
    auto jit_teardown = [&]() {
      // Pop the synthetic frame and restore the ambient snapshot. Nested
      // interpreter re-entries (havel_vm_call -> callFunctionSync) save and
      // restore frame_count_, so the arena still holds our frame here.
      if (frame_count_ >= jit_frame_base) {
        frame_count_ = jit_frame_base - 1;
      }
      // Close open upvalues into this frame's locals BEFORE shrinking the
      // vector - parity with the interpreter's frame pop, which closes them
      // before discarding the frame's region. A compiled function that
      // creates a closure capturing one of its own locals leaves an open
      // cell keyed at an absolute index inside [jit_locals_base,
      // locals.size()); resizing without closing leaves the cell open past
      // the end of the shrunk vector, and every later upvalue access reads
      // or writes out-of-bounds slots (observed as PTR(0) callees and
      // corrupted token state in the tiered self-hosted parse).
      closeFrameUpvalues(static_cast<uint32_t>(jit_locals_base),
                         static_cast<uint32_t>(locals.size()));
      locals.resize(jit_locals_base);
      current_chunk = prev_chunk;
      if (jit_owns_globals && !globals_stack_.empty()) {
        popGlobals();
      }
    };
    try {
      Value result;
      const std::vector<Value> jit_args = jitCallArgs(*callee, args, heap_);
      if (backend_->execute(this, callee->name, jit_args, &result)) {
        setJITActiveClosurePublic(prev_jit_closure);
        jit_teardown();
        pushStack(result);
        return;
      }
      setJITActiveClosurePublic(prev_jit_closure);
      jit_teardown();
      // Backend declined; fall through to the interpreter call path.
    } catch (const JitCoroutineSignal &) {
      // JIT hit a coroutine/scheduler opcode (YIELD, AWAIT, etc.)
      // that requires interpreter frame management. Fall back to
      // the interpreter path below to execute this function call.
      setJITActiveClosurePublic(prev_jit_closure);
      jit_teardown();
      // Fall through to normal interpreter call path
    } catch (...) {
      setJITActiveClosurePublic(prev_jit_closure);
      jit_teardown();
      throw;
    }
  }

  // If so, create a coroutine object and return it instead of executing
  if (callee->is_generator) {
    uint32_t coId = heap_.allocateCoroutine(function_index, 0);
    auto *co = heap_.coroutine(coId);
    co->state = GCHeap::Coroutine::Runnable;
    co->closure_id = closure_id;
    co->chunk = resolve_chunk;

    // Save the caller's locals so nested generators can access outer frames'
    // values
    {
      GCHeap::CallerFrame cf;
      cf.coroutine_id = current_coroutine_id_;
      cf.frame_count = frame_count_;
      cf.ip = 0;
      cf.locals = locals;
      co->caller_stack.push_back(std::move(cf));
    }

    // Generators should NOT copy parent's locals into their own locals.
    // The generator's locals are for its own variables only.
    // Upvalues are accessed through the closure, not through copied locals.
    co->locals.resize(std::max(callee->local_count, callee->param_count), nullptr);

    // Close all open upvalues in the closure by copying their current values.
    // For generators, upvalues must be closed because the generator runs in its
    // own isolated locals context and can't access outer frames' locals
    // directly. Special case for nested generators: if the upvalue points to an
    // outer frame, use the caller coroutine's caller_stack locals to access the
    // value.
    if (closure_id != 0) {
      auto *closure = heap_.closure(closure_id);
      if (closure) {
        for (auto &cell : closure->upvalues) {
          if (cell && cell->is_open) {
            uint32_t abs_index = cell->locals_base + cell->open_index;

            Value closed_val;
            bool found = false;

            if (abs_index < locals.size()) {
              closed_val = locals[abs_index];
              if (!closed_val.isNull()) {
                found = true;
              }
            }

            if (!found && current_coroutine_id_ != UINT32_MAX) {
              auto *walker = heap_.coroutine(current_coroutine_id_);
              while (walker && !found) {
                for (auto cs_it = walker->caller_stack.rbegin();
                     cs_it != walker->caller_stack.rend() && !found; ++cs_it) {
                  if (abs_index < cs_it->locals.size()) {
                    closed_val = cs_it->locals[abs_index];
                    if (!closed_val.isNull()) {
                      found = true;
                    }
                  }
                }
                if (walker->caller_stack.empty())
                  break;
                uint32_t parent_id = walker->caller_stack.back().coroutine_id;
                if (parent_id == current_coroutine_id_ || parent_id == UINT32_MAX)
                  break;
                walker = heap_.coroutine(parent_id);
              }
            }

            cell->closed_value = found ? closed_val : Value::makeNull();
            cell->is_open = false;
            open_upvalues.erase(abs_index);
          }
        }
      }
    }

    co->ip = 0;

    // Copy args into coroutine locals (same as normal call)
    size_t base = 0;
    for (uint32_t i = 0; i < callee->param_count; i++) {
      if (i < args.size()) {
        co->locals[base + i] = std::move(args[i]);
      } else if (i < callee->default_values.size() && callee->default_values[i]) {
        const auto &dv = *callee->default_values[i];
        // Same sentinel expansion as the regular CALL paths
        if (dv.isDefaultArraySentinel()) {
          co->locals[base + i] = Value::makeArrayId(heap_.allocateArray().id);
        } else {
          co->locals[base + i] = dv;
        }
      }
    }

    Value coroutineValue = Value::makeCoroutineId(coId);
    pushStack(coroutineValue);
    return;
  }

  // Debug
  (void)callee_value;

  // Allow fewer arguments than parameters (for default parameters)
  // For variadic functions, allow MORE arguments than parameters
  // Silently drop excess args for non-variadic functions (callback-safe)
  if (callee->variadic_param_index == UINT32_MAX && args.size() > callee->param_count) {
    args.resize(callee->param_count);
  }

  // For variadic functions, require at least as many args as non-variadic
  // params
  if (callee->variadic_param_index != UINT32_MAX && args.size() < callee->variadic_param_index) {
    COMPILER_THROW("Argument count mismatch calling function index " +
                   std::to_string(function_index) + " (expected at least " +
                   std::to_string(callee->variadic_param_index) + ", got " +
                   std::to_string(args.size()) + ")");
  }

  current_chunk = resolve_chunk;

  bool frame_owns_globals = installModuleGlobals(closure_globals);
  // Same-module calls return false and stay O(1); STORE_GLOBAL
  // dual-writes keep globals and the shared module map in sync.

  size_t base = locals.size();
  size_t stack_depth = stack.size(); // Save current stack depth
  size_t needed_locals = std::max(callee->local_count, callee->param_count);
  locals.resize(base + needed_locals, nullptr);
  {
    CallFrame cf;
    cf.function = callee;
    cf.chunk = resolve_chunk;
    cf.ip = 0;
    cf.locals_base = base;
    cf.closure_id = closure_id;
    cf.owns_globals = frame_owns_globals;
    cf.stack_depth = static_cast<uint32_t>(stack_depth);
    if (frame_arena_.size() <= frame_count_) {
      frame_arena_.push_back(std::move(cf));
    } else {
      frame_arena_[frame_count_] = std::move(cf);
    }
  }
  frame_count_++;

  // Function entry breakpoint check
  if (debugger_attached_ && callee && debug_function_breakpoints_.count(callee->name) > 0) {
    debug_step_mode_ = DebugStepMode::Continue;
    if (debug_break_cb_)
      debug_break_cb_();
  }

  // Clear per-frame immutable_locals_ on function entry.
  // Each function's STORE_IMMUT_VAR opcodes will repopulate
  // this set with absolute indices valid for this frame's locals.
  immutable_locals_.clear();

  // Initialize parameter slots: provided args first, then defaults
  // Handle variadic parameters: pack extra args into array

  // Check if last arg is a kwargs object (marked with __kwargs key)
  bool has_kwargs = false;
  auto *kwargs_obj = heap_.object(0);
  if (!args.empty() && args.back().isObjectId()) {
    kwargs_obj = heap_.object(args.back().asObjectId());
    if (kwargs_obj) {
      auto itMarker = kwargs_obj->find("__kwargs");
      if (itMarker != kwargs_obj->end()) {
        has_kwargs = true;
      }
      if (has_kwargs) {
        kwargs_obj->erase("__kwargs");
        args.pop_back();
      } else {
        kwargs_obj = heap_.object(0);
      }
    }
  }

  for (uint32_t i = 0; i < callee->param_count; i++) {
    if (i < args.size()) {
      locals[base + i] = std::move(args[i]);
    } else if (has_kwargs && i < callee->param_names.size() && kwargs_obj) {
      auto it = kwargs_obj->find(callee->param_names[i]);
      if (it != kwargs_obj->end()) {
        locals[base + i] = it->second;
      } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
        const auto &dv = callee->default_values[i].value();
        // Sentinel: dedicated value means "fresh empty array" for arr=[] defaults
        if (dv.isDefaultArraySentinel()) {
          locals[base + i] = Value::makeArrayId(heap_.allocateArray().id);
        } else {
          locals[base + i] = dv;
        }
      } else {
        locals[base + i] = nullptr;
      }
    } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
      const auto &dv = callee->default_values[i].value();
      // Sentinel: dedicated value means "fresh empty array" for arr=[] defaults
      if (dv.isDefaultArraySentinel()) {
        locals[base + i] = Value::makeArrayId(heap_.allocateArray().id);
      } else {
        locals[base + i] = dv;
      }
    } else {
      locals[base + i] = nullptr; // No arg provided, no default
    }
  }
}

void VM::doTailCall(Value callee_value, std::vector<Value> args) {
  // TCO reuses the current frame, so frame_count_ does not grow.
  // Only enforce the real stack limit (frame_count_), not an artificial
  // tail-call counter.

  if (callee_value.isCoroutineId()) {
    doCall(callee_value, std::move(args));
    return;
  }

  if (callee_value.isHostFuncId()) {
    Value result = callHostFunction(callee_value, args);
    if (budget_unwind_no_result_) {
      // Module wrapper cut off by the tick budget with its wrapped frame still
      // live. Leave a normal call-in-flight (no placeholder, no doReturn): the
      // wrapped frame resumes and pushes the result for this frame.
      budget_unwind_no_result_ = false;
      return;
    }
    pushStack(result);
    this->doReturn();
    return;
  }

  // Handle bound methods (lightweight BoundMethod struct)
  if (callee_value.isBoundMethodId()) {
    auto *bm = heap_.boundMethod(callee_value.asBoundMethodId());
    if (bm && (bm->fn.isHostFuncId() || bm->fn.isFunctionObjId() || bm->fn.isClosureId())) {
      std::vector<Value> boundArgs;
      boundArgs.push_back(bm->self);
      boundArgs.insert(boundArgs.end(), args.begin(), args.end());
      doCall(bm->fn, std::move(boundArgs));
      this->doReturn();
      return;
    }
  }

  // Handle callable objects (Lua-style __call / op_call)
  if (callee_value.isObjectId()) {
    auto *obj = heap_.object(callee_value.asObjectId());
    if (obj) {
      Value callFn = Value::makeNull();
      auto *search = obj;
      while (search) {
        auto *val = search->get("__call");
        if (!val)
          val = search->get("op_call");
        if (val) {
          callFn = *val;
          break;
        }
        auto *parentVal = search->get("__proto");
        if (!parentVal)
          parentVal = search->get("__class");
        if (!parentVal)
          parentVal = search->get("__parent");
        if (parentVal && parentVal->isObjectId()) {
          search = heap_.object(parentVal->asObjectId());
        } else {
          break;
        }
      }
      if (!callFn.isNull() &&
          (callFn.isFunctionObjId() || callFn.isClosureId() || callFn.isHostFuncId())) {
        std::vector<Value> callArgs;
        callArgs.push_back(callee_value);
        callArgs.insert(callArgs.end(), args.begin(), args.end());
        doCall(callFn, std::move(callArgs));
        this->doReturn();
        return;
      }
      // Handle bound method objects
      auto fnIt = obj->find("fn");
      auto selfIt = obj->find("self");
      if (fnIt != obj->end() && selfIt != obj->end() &&
          (fnIt->second.isHostFuncId() || fnIt->second.isFunctionObjId() ||
           fnIt->second.isClosureId())) {
        std::vector<Value> boundArgs;
        boundArgs.push_back(selfIt->second);
        boundArgs.insert(boundArgs.end(), args.begin(), args.end());
        doCall(fnIt->second, std::move(boundArgs));
        this->doReturn();
        return;
      }
    }
    COMPILER_THROW("TAIL_CALL: object is not callable");
  }

  const BytecodeChunk *resolve_chunk = current_chunk;
  uint32_t function_index = 0;
  uint32_t closure_id = 0;
  std::shared_ptr<std::unordered_map<std::string, Value>> tail_closure_globals;
  if (callee_value.isFunctionObjId()) {
    function_index = callee_value.asFunctionObjId();
    if (resolve_chunk && !resolve_chunk->getFunction(function_index)) {
      if (main_chunk_ && main_chunk_->getFunction(function_index)) {
        resolve_chunk = main_chunk_.get();
      } else {
        for (auto &pc : persistent_chunks_) {
          if (pc && pc->getFunction(function_index)) {
            resolve_chunk = pc.get();
            break;
          }
        }
      }
      if (!resolve_chunk->getFunction(function_index)) {
        for (auto &[_, mc] : module_chunks_) {
          if (mc && mc->getFunction(function_index)) {
            resolve_chunk = mc.get();
            break;
          }
        }
      }
    }
  } else if (callee_value.isClosureId()) {
    closure_id = callee_value.asClosureId();
    auto *closure = heap_.closure(closure_id);
    if (!closure) {
      COMPILER_THROW("Closure not found: " + std::to_string(closure_id));
    }
    function_index = closure->function_index;
    if (closure->chunk) {
      resolve_chunk = closure->chunk;
    }
    tail_closure_globals = closureModuleGlobals(closure);
  } else {
    std::string typeInfo = "unknown";
    if (callee_value.isNull())
      typeInfo = "null";
    else if (callee_value.isInt())
      typeInfo = "int";
    else if (callee_value.isDouble())
      typeInfo = "double";
    else if (callee_value.isBool())
      typeInfo = "bool";
    else if (callee_value.isStringValId()) {
      typeInfo = current_chunk ? std::string("string_val_id='") +
                                     current_chunk->getString(callee_value.asStringValId()) + "'"
                               : std::string("string_val_id=<") +
                                     std::to_string(callee_value.asStringValId()) + ">";
    } else if (callee_value.isStringId()) {
      auto *sp = heap_.string(callee_value.asStringId());
      typeInfo = sp ? std::string("string_id='") + *sp + "'"
                    : std::string("string_id=<") + std::to_string(callee_value.asStringId()) + ">";
    } else if (callee_value.isArrayId())
      typeInfo = "array_id";
    else if (callee_value.isEnumId())
      typeInfo = "enum_id";
    COMPILER_THROW("TAIL_CALL expects function, closure, or callable object as "
                   "callee (got " +
                   typeInfo + ")");
  }

  if (!resolve_chunk) {
    COMPILER_THROW("No chunk available for tail call");
  }

  const auto *callee = resolve_chunk->getFunction(function_index);
  if (!callee) {
    COMPILER_THROW("Function index not found: " + std::to_string(function_index));
  }

  // Allow fewer arguments than parameters (for default parameters)
  // For variadic functions, allow MORE arguments than parameters
  if (callee->variadic_param_index == UINT32_MAX && args.size() > callee->param_count) {
    COMPILER_THROW("Argument count mismatch for tail call to function index " +
                   std::to_string(function_index) + " (expected at most " +
                   std::to_string(callee->param_count) + ", got " + std::to_string(args.size()) +
                   ")");
  }

  // For variadic functions, require at least as many args as non-variadic
  // params
  if (callee->variadic_param_index != UINT32_MAX && args.size() < callee->variadic_param_index) {
    COMPILER_THROW("Argument count mismatch for tail call to function index " +
                   std::to_string(function_index) + " (expected at least " +
                   std::to_string(callee->variadic_param_index) + ", got " +
                   std::to_string(args.size()) + ")");
  }

  // HAVEL_TRACE_CALLS=1: tail calls bypass doCall (frame reuse), so trace
  // them here to keep the interpreted and tiered call sequences diffable.
  if (const char *tc_env = std::getenv("HAVEL_TRACE_CALLS");
      tc_env && (tc_env[0] == '1' || tc_env[0] == '2')) {
    std::fprintf(stderr, "[call] %s argc=%zu jit=%d closure=%u tail=1", callee->name.c_str(),
                 args.size(), callee->jit_compiled ? 1 : 0, closure_id);
    if (tc_env[0] == '2') {
      for (const auto &a : args)
        std::fprintf(stderr, " 0x%llx", static_cast<unsigned long long>(a.rawBits()));
    }
    std::fprintf(stderr, "\n");
  }

  // TCO: Reuse current frame - update function, reset IP, adjust locals
  auto &current_frame = currentFrame();
  size_t old_base = current_frame.locals_base;

  // Close open upvalues for current frame before reusing it
  // Otherwise closures capturing locals from this frame see corrupted data
  // when the new function overwrites those local slots
  closeFrameUpvalues(static_cast<uint32_t>(old_base), static_cast<uint32_t>(locals.size()));

  // Update frame to point to new function
  current_frame.function = callee;
  current_frame.chunk = resolve_chunk;
  current_frame.ip = 0;
  current_frame.closure_id = closure_id;
  current_chunk = resolve_chunk;
  if (tail_closure_globals && tail_closure_globals != globals_identity_) {
    if (!current_frame.owns_globals) {
      pushGlobalsMove();
      current_frame.owns_globals = true;
    }
    // VM-OPT-001: cache lineages park the outgoing ambient under its
    // identity before swapping the target in (the flag lives on the
    // stack frame this activation already owns). Copy-managed lineages
    // (module-fn wrapper) keep the copy install; their pop drops the
    // map and the wrapper epilogue keeps the sidecar authoritative.
    const bool tail_cached = !globals_stack_.empty() && globals_stack_.back().ambient_cached;
    if (tail_cached && globals_identity_) {
      ambient_cache_[globals_identity_].swap(globals);
    }
    installModuleGlobals(tail_closure_globals, /*push=*/false,
                         /*use_cache=*/tail_cached);
  }
  // Keep same locals base

  // Resize locals if needed (reuse existing space)
  size_t new_locals_needed = old_base + callee->local_count;
  if (locals.size() < new_locals_needed) {
    locals.resize(new_locals_needed, nullptr);
  }

  // Tail-call reuses the same frame but a different function; the new
  // function's val declarations will repopulate immutable_locals_
  immutable_locals_.clear();

  // Check if last arg is a kwargs object (marked with __kwargs key)
  bool has_kwargs = false;
  auto *kwargs_obj = heap_.object(0);
  if (!args.empty() && args.back().isObjectId()) {
    kwargs_obj = heap_.object(args.back().asObjectId());
    if (kwargs_obj) {
      auto itMarker = kwargs_obj->find("__kwargs");
      if (itMarker != kwargs_obj->end()) {
        has_kwargs = true;
      }
      if (has_kwargs) {
        kwargs_obj->erase("__kwargs");
        args.pop_back();
      } else {
        kwargs_obj = heap_.object(0);
      }
    }
  }

  // Set up arguments in the reused frame (at old_base): provided args first,
  // then kwargs, then defaults Handle variadic parameters: pack extra args into
  // array
  for (uint32_t i = 0; i < callee->param_count; i++) {
    if (callee->variadic_param_index != UINT32_MAX && i == callee->variadic_param_index) {
      // Variadic parameter: pack remaining args into array
      auto arrRef = heap_.allocateArray();
      auto *arr = heap_.array(arrRef.id);
      for (size_t j = i; j < args.size(); j++) {
        arr->push_back(std::move(args[j]));
      }
      locals[old_base + i] = Value::makeArrayId(arrRef.id);
    } else if (i < args.size()) {
      locals[old_base + i] = std::move(args[i]);
    } else if (has_kwargs && i < callee->param_names.size() && kwargs_obj) {
      auto it = kwargs_obj->find(callee->param_names[i]);
      if (it != kwargs_obj->end()) {
        locals[old_base + i] = it->second;
      } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
        const auto &dv = callee->default_values[i].value();
        if (dv.isDefaultArraySentinel()) {
          locals[old_base + i] = Value::makeArrayId(heap_.allocateArray().id);
        } else {
          locals[old_base + i] = dv;
        }
      } else {
        locals[old_base + i] = nullptr;
      }
    } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
      const auto &dv = callee->default_values[i].value();
      if (dv.isDefaultArraySentinel()) {
        locals[old_base + i] = Value::makeArrayId(heap_.allocateArray().id);
      } else {
        locals[old_base + i] = dv;
      }
    } else {
      locals[old_base + i] = nullptr;
    }
  }

  // Clear remaining locals from old function
  // Start after callee's params (which may include defaults set above),
  // not after the provided args count
  for (size_t i = old_base + callee->param_count; i < new_locals_needed; i++) {
    locals[i] = nullptr;
  }
}

void VM::closeFrameUpvalues(uint32_t locals_base, uint32_t locals_end) {
  if (locals_end < locals_base) {
    return;
  }

  std::vector<uint32_t> to_close;
  to_close.reserve(open_upvalues.size());
  for (const auto &[index, _] : open_upvalues) {
    if (index >= locals_base && index < locals_end) {
      to_close.push_back(index);
    }
  }

  for (uint32_t index : to_close) {
    auto it = open_upvalues.find(index);
    if (it == open_upvalues.end() || !it->second) {
      continue;
    }
    auto &cell = it->second;
    // Respect an existing capture: a goroutine spawn may have closed this
    // cell already (closeOpenUpvaluesForSpawn captures the spawning scope's
    // value), and the shared locals array under this index can since have
    // been reused by other frames (goroutines start at locals_base 0, so
    // their STORE_VAR writes overlap the spawning frame's slots). Closing
    // here with the reused value would corrupt the capture (e.g. a captured
    // channel replaced by an int). UpvalueCell::close is idempotent — the
    // first close wins — so route through it.
    if (index < locals.size()) {
      cell->close(locals[index]);
    } else {
      cell->close(nullptr);
    }
    open_upvalues.erase(it);
  }
}

std::vector<Value> VM::stackValuesForRoots() const {
  std::vector<Value> values;
  values.reserve(stack.size() + 64);
  // Same order as the old std::stack extraction (top to bottom) so
  // diagnostic outputs and root ordering stay identical.
  for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
    values.push_back(*it);
  }
  for (const auto &gframe : globals_stack_) {
    for (const auto &[_, v] : gframe.first) {
      values.push_back(v);
    }
  }
  for (const auto &[_, v] : thread_results_) {
    values.push_back(v);
  }
  for (const auto &[_, v] : timeout_results_) {
    values.push_back(v);
  }
  for (const auto &[_, v] : interval_results_) {
    values.push_back(v);
  }
  for (const auto &[_, v] : interval_captured_closures_) {
    values.push_back(v);
  }
  for (const auto &[_, v] : timeout_captured_closures_) {
    values.push_back(v);
  }
  for (const auto &[_, v] : thread_captured_closures_) {
    values.push_back(v);
  }
  for (const auto &[_, ov] : overloaded_methods_) {
    for (const auto &v : ov) {
      values.push_back(v);
    }
  }
  for (const auto &[_, oref] : function_properties_) {
    values.push_back(Value::makeObjectId(oref.id));
  }
  for (const auto &[_, oref] : closure_properties_) {
    values.push_back(Value::makeObjectId(oref.id));
  }
  for (const auto &[_, oref] : hostfunc_properties_) {
    values.push_back(Value::makeObjectId(oref.id));
  }
  for (const auto &[_, thunk] : direct_call_thunks_) {
    for (const auto &call : thunk.calls) {
      for (const auto &arg : call.args) {
        values.push_back(arg);
      }
    }
  }
  if (current_exception_.isErrorId()) {
    values.push_back(current_exception_);
  }
  if (current_coroutine_id_ != UINT32_MAX) {
    values.push_back(Value::makeCoroutineId(current_coroutine_id_));
  }
  for (const auto &pc : pending_calls) {
    values.push_back(pc.fn);
    for (const auto &arg : pc.args) {
      values.push_back(arg);
    }
  }
  for (const auto &[_, chunk] : module_chunks_) {
    if (!chunk)
      continue;
    for (const auto &func : chunk->getAllFunctions()) {
      for (const auto &constVal : func.constants) {
        values.push_back(constVal);
      }
    }
  }
  for (const auto &chunk : persistent_chunks_) {
    if (!chunk)
      continue;
    for (const auto &func : chunk->getAllFunctions()) {
      for (const auto &constVal : func.constants) {
        values.push_back(constVal);
      }
    }
  }
  for (const auto &mg : imported_module_globals_) {
    if (!mg)
      continue;
    for (const auto &[_, v] : *mg) {
      values.push_back(v);
    }
  }
  // Scheduler goroutine roots
  if (scheduler_) {
    auto scheduler_roots = scheduler_->getGCRoots();
    values.insert(values.end(), scheduler_roots.begin(), scheduler_roots.end());
  }
  return values;
}

std::vector<uint32_t> VM::activeClosureIdsForRoots() const {
  std::vector<uint32_t> closure_ids;
  closure_ids.reserve(frame_count_);
  for (size_t i = 0; i < frame_count_; ++i) {
    const auto &frame = frame_arena_[i];
    if (frame.closure_id != 0) {
      closure_ids.push_back(frame.closure_id);
    }
  }
  return closure_ids;
}

void VM::maybeCollectGarbage() {
  maybeCollectGarbageWithExtraRoots({});
}

void VM::maybeCollectGarbageAtJitCheckpoint(const std::vector<Value> &extra_roots) {
  // A checkpoint may collect only at the OUTERMOST live native frame
  // (native_jit_depth_ == 1). The spill covers just this frame's locals and
  // operand stack; DEEPER-STACKED compiled frames (parseTokens -> parseExpr
  // -> nud in the self-hosted compiler) hold live object ids in their own
  // native registers that this spill cannot see - collecting here would
  // sweep them (nondeterministic "unknown object id" / stale-id
  // corruption, first seen in the tiered self-hosted parse). Deferring is
  // cheap: every compiled frame that CALLS others returns through its
  // caller's own backedge checkpoints, so the outermost frame keeps the GC
  // live; single-level compiled loops (tier_bench_loop, the parity-gate
  // scripts) collect exactly as before.
  if (native_jit_depth_ > 1)
    return;
  if (gc_suspend_counter_ > 0)
    return;
  maybeCollectGarbageWithExtraRoots(extra_roots);
}

// Live-JIT-frame gate (Backend.hpp NativeJitFrameScope). Free functions
// because Backend.hpp is included before the VM class is complete.
void native_jit_frame_enter(VM *vm) {
  vm->nativeJitFrameEnter();
}

void native_jit_frame_exit(VM *vm) {
  vm->nativeJitFrameExit();
}

void VM::maybeCollectGarbageWithExtraRoots(const std::vector<Value> &extra_roots) {
  if (gc_suspend_counter_ > 0)
    return;
  // Live-JIT-frame gate: a collection beneath compiled code would sweep
  // objects whose only references are native-frame words (registers,
  // spill slots) no root set scans. The Cranelift loop checkpoint is the
  // sanctioned exception - it spills its frame's live values and enters
  // through maybeCollectGarbageAtJitCheckpoint.
  if (native_jit_depth_ > 0)
    return;
  // Building the root snapshot is expensive (full operand-stack copy plus
  // globals, closure table and scheduler roots — measured at 41% of a
  // property-heavy benchmark's runtime). The dispatch loop calls this
  // every 8192 instructions, so probe the cheap gate first and only pay
  // for the snapshot when a collection will actually run.
  if (!heap_.shouldMaybeCollect())
    return;
  std::vector<Value> scheduler_roots;
  if (scheduler_) {
    scheduler_roots = scheduler_->getGCRoots();
  }
  // Chunk-constant roots: chunks retained by the VM (main/persistent/module)
  // hold heap references in their per-function constants and default values
  // - the .hvc load path rewrites FunctionObjId constants into load-time
  // closures (VM.cpp module-load), and the tier-1 lowering bakes constant
  // values as immediates into compiled code. The GC's closure scan only
  // sees chunk constants TRANSITIVELY (via a marked closure whose .chunk is
  // this chunk); when no rooted closure references the chunk - the warm
  // module-restore path - the load-time constant closures were unrooted and
  // swept, leaving baked immediates pointing at recycled ids (tiered
  // self-hosted parse corruption: token objects reused as closures, null
  // callees). Chunks the VM keeps alive have live constants by definition.
  auto collect_chunk_roots = [&scheduler_roots](const BytecodeChunk *chunk) {
    if (!chunk)
      return;
    for (size_t fi = 0; fi < chunk->getFunctionCount(); ++fi) {
      const auto *func = chunk->getFunction(static_cast<uint32_t>(fi));
      if (!func)
        continue;
      for (const auto &c : func->constants) {
        if (c.isClosureId() || c.isFunctionObjId() || c.isObjectId() || c.isArrayId() ||
            c.isStringId()) {
          scheduler_roots.push_back(c);
        }
      }
      for (const auto &dv : func->default_values) {
        if (dv.has_value() && (dv->isClosureId() || dv->isFunctionObjId() || dv->isObjectId() ||
                               dv->isArrayId() || dv->isStringId())) {
          scheduler_roots.push_back(*dv);
        }
      }
    }
  };
  collect_chunk_roots(main_chunk_.get());
  for (const auto &pc : persistent_chunks_) {
    collect_chunk_roots(pc.get());
  }
  for (const auto &[_, mc] : module_chunks_) {
    collect_chunk_roots(mc.get());
  }
  // JIT safe-point roots (spilled native-frame values) ride the same
  // extra-roots slot as the scheduler's.
  scheduler_roots.insert(scheduler_roots.end(), extra_roots.begin(), extra_roots.end());
  // Boxed (captured) local cells: a born-closed cell owns its variable's
  // value. The cell itself is a shared_ptr held by closures and by the
  // open_upvalues map, but if every closure holding it became unreachable
  // while the defining frame is still live (it reads through the box map),
  // the VALUE inside the cell has no other reference - root it here so a
  // collection cannot free what loadLocalRouted would still hand out.
  for (const auto &[_, cell] : open_upvalues) {
    if (cell && !cell->is_open && !cell->closed_value.isNull()) {
      scheduler_roots.push_back(cell->closed_value);
    }
  }
  heap_.maybeCollectGarbage(
      stackValuesForRoots(), locals, globals, activeClosureIdsForRoots(),
      [this](uint32_t index) -> std::optional<Value> {
        if (index >= locals.size()) {
          return std::nullopt;
        }
        return locals[index];
      },
      scheduler_roots);
}

void VM::drainFinalizers() {
  auto finalizers = heap_.drainFinalizers();
  for (auto &[objId, entry] : finalizers) {
    auto *val = entry.get("op_destructor");
    if (val && (val->isFunctionObjId() || val->isClosureId() || val->isHostFuncId())) {
      try {
        callFunctionSync(*val, {Value::makeObjectId(objId)});
      } catch (...) {
      }
    }
  }
}

void VM::collectGarbage() {
  if (gc_suspend_counter_ > 0)
    return;
  if (trace_gc_) {
    traceGC("Starting garbage collection");
  }
  std::vector<Value> scheduler_roots;
  if (scheduler_) {
    scheduler_roots = scheduler_->getGCRoots();
  }
  // Boxed (captured) local cells: see maybeCollectGarbageWithExtraRoots -
  // born-closed cells own their variable's value even when no reachable
  // closure still holds the cell.
  for (const auto &[_, cell] : open_upvalues) {
    if (cell && !cell->is_open && !cell->closed_value.isNull()) {
      scheduler_roots.push_back(cell->closed_value);
    }
  }
  heap_.collectGarbage(
      stackValuesForRoots(), locals, globals, activeClosureIdsForRoots(),
      [this](uint32_t index) -> std::optional<Value> {
        if (index >= locals.size()) {
          return std::nullopt;
        }
        return locals[index];
      },
      scheduler_roots);
  if (trace_gc_) {
    traceGC("Garbage collection completed");
  }
}

void VM::stepGarbageCollection(size_t work_budget) {
  std::vector<Value> scheduler_roots;
  if (scheduler_) {
    scheduler_roots = scheduler_->getGCRoots();
  }
  // Boxed (captured) local cells: see maybeCollectGarbageWithExtraRoots -
  // born-closed cells own their variable's value even when no reachable
  // closure still holds the cell.
  for (const auto &[_, cell] : open_upvalues) {
    if (cell && !cell->is_open && !cell->closed_value.isNull()) {
      scheduler_roots.push_back(cell->closed_value);
    }
  }
  heap_.stepGarbageCollection(
      stackValuesForRoots(), locals, globals, activeClosureIdsForRoots(),
      [this](uint32_t index) -> std::optional<Value> {
        if (index >= locals.size()) {
          return std::nullopt;
        }
        return locals[index];
      },
      work_budget, scheduler_roots);
}

void VM::garbageCollectionSafePoint(size_t work_budget) {
  if (active_hotkey_executions_.load(std::memory_order_acquire) != 0) {
    return;
  }
  stepGarbageCollection(work_budget);
}

// ============================================================================
// Stack helpers - extracted from executeInstruction to reduce stack frame size
// ============================================================================

Value VM::popStack() {
  if (stack.empty()) {
    if (frame_count_ > 0) {
      const auto &frame = currentFrame();
      ::havel::error("Stack underflow in function '{}' at IP {}", frame.function->name, frame.ip);
      if (frame.ip < frame.function->instructions.size()) {
        const auto &instr = frame.function->instructions[frame.ip];
        ::havel::error("Offending Instruction: IP {} OpCode {}", frame.ip,
                       static_cast<int>(instr.opcode));
      }
    }
    COMPILER_THROW("Stack underflow");
  }
  Value value = stack.back();
  stack.pop_back();
  return value;
}

bool VM::memberGetPublic(uint64_t receiver_bits, uint64_t key_bits, Value *out, bool *cacheable) {
  Value receiver = Value::fromRawBits(receiver_bits);
  Value key_value = Value::fromRawBits(key_bits);

  // Interpreter OBJECT_GET parity (VMCollections.cpp) for receivers the
  // object bridges see: arrays support numeric indices and `len`;
  // everything object-like resolves through the class chain. Function
  // objects, intervals, and string prototypes go through the dispatch
  // fallback at the end.

  if (receiver.isArrayId()) {
    auto *array = heap_.array(receiver.asArrayId());
    if (key_value.isInt() && array) {
      int64_t index = key_value.asInt();
      if (index < 0)
        index = static_cast<int64_t>(array->size()) + index;
      if (index >= 0 && static_cast<size_t>(index) < array->size()) {
        *out = (*array)[static_cast<size_t>(index)];
        return true;
      }
      *out = Value::makeNull();
      return true;
    }
    auto key = resolveKey(key_value);
    if (key && *key == "len" && array) {
      *out = Value::makeInt(static_cast<int64_t>(array->size()));
      return true;
    }
    // Prototype methods (push/map/...) bind host functions; fall through
    // to the generic dispatch so the method binding matches exactly.
  }

  if (receiver.isObjectId()) {
    // Lazy module proxy trap, mirroring the interpreter's OBJECT_GET
    // (VMCollections.cpp): a proxy carries only __lazy__/__module__
    // markers; trigger module initialization and swap in the loaded
    // namespace. Without this, JIT-compiled member reads (TID.NewLine in
    // the self-hosted parser's skipCommentsAndNewlines, bc.* fields in
    // scopeResolveUpvalue) resolved against the bare proxy and read
    // null - the parser loop then never advanced and hung.
    auto *proxy = heap_.object(receiver.asObjectId());
    if (proxy) {
      auto *lazyFlag = proxy->get("__lazy__");
      if (lazyFlag && lazyFlag->isBool() && lazyFlag->asBool()) {
        auto *modNameVal = proxy->get("__module__");
        std::string modName;
        if (modNameVal) {
          if (modNameVal->isStringId()) {
            if (auto *s = heap_.string(modNameVal->asStringId()))
              modName = *s;
          } else if (modNameVal->isStringValId()) {
            modName = current_chunk ? current_chunk->getString(modNameVal->asStringValId())
                                    : std::string();
          }
        }
        if (!modName.empty()) {
          ensureModuleLoaded(modName);
          auto git = globals.find(modName);
          if (git != globals.end() && git->second.isObjectId()) {
            auto *proxyObj = heap_.object(git->second.asObjectId());
            if (proxyObj) {
              auto *lf = proxyObj->get("__lazy__");
              if (lf && lf->isBool() && lf->asBool()) {
                globals.erase(git);
              }
            }
          }
          git = globals.find(modName);
          if (git != globals.end() && git->second.isObjectId()) {
            receiver = git->second;
          } else {
            std::string capModName = modName;
            capModName[0] = static_cast<char>(toupper(static_cast<unsigned char>(capModName[0])));
            git = globals.find(capModName);
            if (git != globals.end() && git->second.isObjectId()) {
              receiver = git->second;
            }
          }
        }
      }
    }
    auto key = resolveKey(key_value);
    if (!key) {
      *out = Value::makeNull();
      if (cacheable)
        *cacheable = true;
      return true;
    }
    auto *obj = heap_.object(receiver.asObjectId());
    if (receiver.asObjectId() == globals_mirror_object_id_) {
      *out = lookupGlobalByKey(*key);
      // Globals change without an object shape bump; an IC entry keyed on
      // shape_version would serve stale reads forever.
      if (cacheable)
        *cacheable = false;
      return true;
    }
    if (!obj) {
      *out = Value::makeNull();
      if (cacheable)
        *cacheable = true;
      return true;
    }

    // Numeric index with positional semantics (interp OBJECT_GET
    // VMCollections.cpp:1616): obj[0] / obj[-1] resolve through key ORDER,
    // not by stringifying the index.
    if (key_value.isInt()) {
      int64_t index = key_value.asInt();
      auto keys = obj->getKeys();
      if (index < 0)
        index = static_cast<int64_t>(keys.size()) + index;
      if (index >= 0 && static_cast<size_t>(index) < keys.size()) {
        auto *val = obj->get(keys[static_cast<size_t>(index)]);
        *out = val ? *val : Value::makeNull();
      } else {
        *out = Value::makeNull();
      }
      if (cacheable)
        *cacheable = true;
      return true;
    }

    // Property-getter interceptor (interp VMCollections.cpp:1651): a
    // string __class with a registered __get_<field> prototype method
    // intercepts the read; the getter runs host code and may mutate
    // state, so the result is never IC-cached.
    {
      auto *classVal = obj->get("__class");
      if (classVal && (classVal->isStringValId() || classVal->isStringId())) {
        std::string getterName = "__get_" + *key;
        auto getter = getPrototypeMethod(receiver, getterName);
        if (getter) {
          try {
            Value r = callHostFunction(Value::makeHostFuncId(*getter), {receiver});
            *out = std::move(r);
            if (cacheable)
              *cacheable = false;
            return true;
          } catch (...) {
          }
        }
      }
    }

    // Proto/class chain walk tracking found_on_prototype (interp
    // VMCollections.cpp:1666-1688).
    Value found_val = Value::makeNull();
    bool found_on_prototype = false;
    GCHeap::ObjectEntry *current_obj = obj;
    while (current_obj) {
      auto *val = current_obj->get(*key);
      if (val) {
        found_val = *val;
        found_on_prototype = (current_obj != obj);
        break;
      }
      auto *parent_val = current_obj->get("__proto");
      if (!parent_val)
        parent_val = current_obj->get("__class");
      if (!parent_val)
        parent_val = current_obj->get("__struct");
      if (!parent_val)
        parent_val = current_obj->get("__parent");
      if (parent_val && parent_val->isObjectId()) {
        current_obj = heap_.object(parent_val->asObjectId());
      } else {
        current_obj = nullptr;
      }
    }

    if (!found_val.isNull()) {
      // Bare read of a zero-arg proto method auto-calls it with the
      // receiver (interp VMCollections.cpp:1695-1728). Side effects: not
      // IC-cached (stale stateful reads; observed c.bump returning the
      // fn value at the first tiered call).
      if (found_on_prototype && (found_val.isFunctionObjId() || found_val.isClosureId())) {
        uint32_t fi = found_val.isFunctionObjId()
                          ? found_val.asFunctionObjId()
                          : (heap_.closure(found_val.asClosureId())
                                 ? heap_.closure(found_val.asClosureId())->function_index
                                 : UINT32_MAX);
        const BytecodeFunction *bf = nullptr;
        const BytecodeChunk *fn_chunk = current_chunk;
        if (found_val.isClosureId()) {
          auto *closure = heap_.closure(found_val.asClosureId());
          if (closure && closure->chunk)
            fn_chunk = closure->chunk;
        }
        auto resolveFn = [&](const BytecodeChunk *ch) -> const BytecodeFunction * {
          return (ch && fi != UINT32_MAX) ? ch->getFunction(fi) : nullptr;
        };
        bf = resolveFn(fn_chunk);
        if (!bf)
          bf = resolveFn(main_chunk_.get());
        if (!bf) {
          for (auto &pc : persistent_chunks_)
            if (!bf)
              bf = resolveFn(pc.get());
        }
        if (!bf) {
          for (auto &[_, mc] : module_chunks_)
            if (!bf)
              bf = resolveFn(mc.get());
        }
        if (bf && bf->param_count <= 1 &&
            (bf->param_count == 0 || (!bf->param_names.empty() && bf->param_names[0] == "self"))) {
          *out = callFunction(found_val, {receiver});
          if (cacheable)
            *cacheable = false;
          return true;
        }
      }
      *out = found_val;
      if (cacheable)
        *cacheable = true;
      return true;
    }

    // Built-in .len property (interp VMCollections.cpp:1732): key count
    // for objects.
    if (*key == "len") {
      auto keys = obj->getKeys();
      *out = Value::makeInt(static_cast<int64_t>(keys.size()));
      if (cacheable)
        *cacheable = true;
      return true;
    }

    // Built-in prototype method binding (interp VMCollections.cpp:1737):
    // allocates a fresh bound object {fn, self} per read; identity is
    // observable, so never IC-cache.
    {
      auto method = getPrototypeMethod(receiver, *key);
      if (method) {
        auto boundRef = heap_.allocateObject();
        auto *bObj = heap_.object(boundRef.id);
        (*bObj)["fn"] = Value::makeHostFuncId(getHostFunctionIndex(host_function_names_[*method]));
        (*bObj)["self"] = receiver;
        *out = Value::makeObjectId(boundRef.id);
        if (cacheable)
          *cacheable = false;
        return true;
      }
    }

    // Autovivification (interp VMCollections.cpp:1745-1773): missing
    // reads on __vivify objects create + persist a sub-object. Side
    // effect: never IC-cache.
    {
      auto *vivify = obj->get("__vivify");
      if (vivify && !vivify->isNull() && (!vivify->isBool() || vivify->asBool())) {
        auto subRef = heap_.allocateObject();
        auto *subObj = heap_.object(subRef.id);
        (*subObj)["__vivify"] = *vivify;
        auto *autoSaveRoot = obj->get("__autosave_root");
        if (autoSaveRoot)
          (*subObj)["__autosave_root"] = *autoSaveRoot;
        auto *parentPath = obj->get("__cfg_path");
        std::string childPath;
        if (parentPath && parentPath->isStringValId()) {
          auto *parentStr = heap_.string(parentPath->asStringValId());
          childPath = parentStr ? (*parentStr + "." + *key) : *key;
        } else {
          childPath = *key;
        }
        auto pathRef = heap_.allocateString(childPath);
        (*subObj)["__cfg_path"] = Value::makeStringValId(pathRef.id);
        obj->set(*key, Value::makeObjectId(subRef.id));
        *out = Value::makeObjectId(subRef.id);
        if (cacheable)
          *cacheable = false;
        return true;
      }
    }

    *out = Value::makeNull();
    if (cacheable)
      *cacheable = true;
    return true;
  }

  // Function objects, intervals/timeouts, strings, sets: execute the real
  // OBJECT_GET against the shared stack (balanced push/pull, isolated).
  const size_t depth_before = stack.size();
  pushStack(receiver);
  pushStack(key_value);
  Instruction instr;
  instr.opcode = OpCode::OBJECT_GET;
  try {
    executeInstruction(instr);
    if (!stack.empty()) {
      *out = stack.back();
      stack.pop_back();
    } else {
      *out = Value::makeNull();
    }
    truncateStackPublic(depth_before);
    return true;
  } catch (...) {
    truncateStackPublic(depth_before);
    *out = Value::makeNull();
    return false;
  }
}

uint64_t VM::indexAssignPublic(uint64_t container_bits, uint64_t key_bits, uint64_t val_bits) {
  Value container = Value::fromRawBits(container_bits);
  Value index_or_key = Value::fromRawBits(key_bits);
  Value value = Value::fromRawBits(val_bits);

  // Parity with the interpreter's ARRAY_SET (VMCollections.cpp): array fast
  // path, then set, then object semantics including op_index_set dispatch,
  // the globals-mirror special case, resolveKey, and the object GC write
  // barrier. On bail shapes the caller contract returns the value word.

  if (container.isArrayId()) {
    // indexFromValue accepts int AND double (truncating), matching the
    // interp ARRAY_SET. The previous isInt() gate silently dropped
    // num-keyed writes (arr[i] = v no-opped under tiering).
    auto index = indexFromValue(index_or_key);
    if (!index)
      return val_bits;
    auto *array = heap_.array(container.asArrayId());
    if (!array)
      return val_bits;
    if (array->frozen)
      return val_bits;
    int64_t idx = *index;
    if (idx < 0) {
      idx = static_cast<int64_t>(array->size()) + idx;
      if (idx < 0)
        return val_bits;
    }
    const auto idx_size = static_cast<size_t>(idx);
    if (idx_size >= 100'000'000)
      return val_bits;
    const size_t old_size = array->size();
    if (idx_size >= old_size) {
      array->resize(idx_size + 1, Value::makeNull());
    }
    (*array)[idx_size] = value;
    heap_.writeArrayBarrier(array->data, value);
    heap_.bumpArrayVersion(container.asArrayId());
    if (old_size != array->size()) {
      emitVariableChanged("@A" + std::to_string(container.asArrayId()) + ":length");
    }
    emitVariableChanged("@A" + std::to_string(container.asArrayId()) + ":[" + std::to_string(idx) +
                        "]");
    return container_bits;
  }

  if (container.isSetId()) {
    auto key = resolveKey(index_or_key);
    if (!key)
      return val_bits;
    auto *set = heap_.set(container.asSetId());
    if (!set)
      return val_bits;
    bool present = false;
    if (value.isBool()) {
      present = value.asBool();
    } else if (value.isInt()) {
      present = value.asInt() != 0;
    } else if (value.isDouble()) {
      present = value.asDouble() != 0.0;
    } else {
      return val_bits;
    }
    if (present) {
      (*set)[*key] = Value::makeNull();
      heap_.writeSetBarrier(*set, *key, Value::makeNull());
      heap_.bumpSetVersion(container.asSetId());
    } else {
      set->erase(*key);
      heap_.bumpSetVersion(container.asSetId());
    }
    return container_bits;
  }

  if (container.isObjectId()) {
    // Operator overloading: op_index_set takes precedence (matches the
    // interpreter), executing the method and pushing the container.
    Value opIndexSet = getHostObjectField(ObjectRef{container.asObjectId(), true}, "op_index_set");
    if (!opIndexSet.isNull() &&
        (opIndexSet.isFunctionObjId() || opIndexSet.isClosureId() || opIndexSet.isHostFuncId())) {
      callFunction(opIndexSet, {container, index_or_key, value});
      return container_bits;
    }
    auto key = resolveKey(index_or_key);
    if (!key)
      return val_bits;
    auto *object = heap_.object(container.asObjectId());
    if (!object)
      return val_bits;
    // object->set() bumps shape_version, which the JIT's inline-cached
    // collection reads (object_get_raw_ic) key their staleness check on;
    // (*object)[key] does not bump, so cached reads would serve stale
    // values forever after any write (the binding-power table built by
    // JIT'd getBPTABLE read back as empty through the cache).
    object->set(*key, value);
    if (container.asObjectId() == globals_mirror_object_id_) {
      globals[*key] = value;
    }
    heap_.writeObjectBarrier(object->data, *key, value);
    return container_bits;
  }

  return val_bits;
}

void VM::pushStack(Value value) {
  if (stack.size() >= 1'000'000) {
    COMPILER_THROW("Expression stack overflow");
  }
  stack.push_back(std::move(value));
}

uint32_t VM::toAbsoluteLocal(uint32_t local_index) {
  size_t base = frame_count_ > 0 ? currentFrame().locals_base : 0;
  size_t result = base + local_index;
  // Defensive: check for overflow or excessive index
  if (result > 1000000 || result > UINT32_MAX) {
    COMPILER_THROW("Local variable index overflow: base=" + std::to_string(base) +
                   ", local=" + std::to_string(local_index));
  }
  return static_cast<uint32_t>(result);
}

void VM::ensureLocalIndex(uint32_t absolute_index) {
  if (absolute_index >= locals.size()) {
    // Defensive: prevent overflow when absolute_index is near UINT32_MAX
    // Also prevent excessive resizing (sanity check: max 1M locals)
    if (absolute_index > 1000000) {
      COMPILER_THROW("Local variable index too large: " + std::to_string(absolute_index));
    }
    size_t new_size = static_cast<size_t>(absolute_index) + 1;
    locals.resize(new_size, nullptr);
  }
}

std::shared_ptr<GCHeap::UpvalueCell> VM::boxLocal(uint32_t abs, uint32_t frame_rel_index) {
  auto it = open_upvalues.find(abs);
  if (it != open_upvalues.end() && it->second) {
    return it->second;
  }
  ensureLocalIndex(abs);
  auto cell = std::make_shared<GCHeap::UpvalueCell>();
  // Born CLOSED: the cell owns the value from its first capture on and the
  // flat slot holds a stale copy only. This is what makes a goroutine's
  // write to an enclosing function-local visible to the parent - both sides
  // route through this heap cell (loadLocalRouted/storeLocalRouted and the
  // LOAD/STORE_UPVALUE handlers), which no fiber snapshot touches. See
  // docs/known-issues/goroutine-local-write.md.
  cell->is_open = false;
  cell->open_index = frame_rel_index; // vestigial, kept for diagnostics
  cell->locals_base = abs >= frame_rel_index ? abs - frame_rel_index : 0;
  cell->closed_value = locals[abs];
  open_upvalues.emplace(abs, cell);
  if (frame_count_ > 0) {
    auto &frame = frame_arena_[frame_count_ - 1];
    if (frame.function) {
      // Stamp the defining function for the tiering gate: compiled code
      // writes flat slots and would diverge from the box (maybeTierUp
      // refuses these functions).
      functions_with_captured_locals_.insert(frame.function);
    }
  }
  return cell;
}

void VM::doReturn() {
  tail_call_depth_ = 0;
  if (frame_count_ == 0) {
    return;
  }

  // Execute deferred closures in reverse order (LIFO)
  // Copy the defer stack first since callFunction may reallocate frame_arena_
  auto deferred_copy = frame_arena_[frame_count_ - 1].defer_stack;
  frame_arena_[frame_count_ - 1].defer_stack.clear();
  while (!deferred_copy.empty()) {
    Value defer_fn = deferred_copy.back();
    deferred_copy.pop_back();
    if (defer_fn.isClosureId() || defer_fn.isFunctionObjId() || defer_fn.isHostFuncId()) {
      try {
        callFunction(defer_fn, {});
      } catch (...) {
        // Swallow exceptions in deferred code to allow remaining defers to run
      }
    }
  }

  // Entry stack depth of the frame being returned. A callee's RETURN only
  // pops a value when its body actually pushed one above this depth.
  // Statement-final implicit returns leave nothing above stack_depth, so an
  // unconditional pop steals a pending operand the CALLER left beneath the
  // frame (e.g. `go worker()` = LOAD_GLOBAL thread_spawn; LOAD_GLOBAL
  // worker; CALL 0; CALL 1: CALL 0 runs the worker inline with thread_spawn
  // still on the stack; the worker's implicit return popped thread_spawn as
  // its "return value" and the re-push left the stack at [thread_spawn],
  // making CALL 1 underflow).
  auto finished = frame_arena_[frame_count_ - 1];
  const size_t frame_entry_depth = finished.stack_depth;

  Value ret = nullptr;
  if (stack.size() > frame_entry_depth) {
    ret = popStack();
  }

  // Materialize chunk-relative StringValId values into heap-stable StringId
  // while current_chunk still points to the callee's chunk. StringValId is
  // a chunk-local index — after restoring the parent frame's chunk it would
  // resolve to the wrong string. Deep walk handles objects/arrays too.
  if (current_chunk && (ret.isStringValId() || ret.isObjectId() || ret.isArrayId())) {
    ret = deepMaterializeStrings(ret, current_chunk);
  }

  frame_count_--;

  // Restore current_chunk from parent frame
  if (frame_count_ > 0) {
    current_chunk = frame_arena_[frame_count_ - 1].chunk;
  }

  // Restore globals if this frame swapped them (module closure call)
  if (finished.owns_globals && !globals_stack_.empty()) {
    popGlobals();
    // Refresh the caller's globals from the shared module map when caller
    // and callee share the same module globals (same-module nested call).
    // The callee's STORE_GLOBAL persisted writes to the shared map, but the
    // caller's saved copy predates them; without this refresh module state
    // like display._dpy/_initialized written by a nested same-module call
    // would be lost when the caller's stale copy is restored. The original
    // buggy ClosureId wrapper (owns_globals=true, no push) hid this by
    // accidentally leaving globals on the working copy.
    // Only keys the callee chain actually wrote are copied (tracked in
    // written_globals), keeping the hot self-hosted parser path cheap.
    if (frame_count_ > 0) {
      uint32_t callerCid = frame_arena_[frame_count_ - 1].closure_id;
      uint32_t calleeCid = finished.closure_id;
      if (callerCid != 0 && calleeCid != 0) {
        auto *cc = heap_.closure(callerCid);
        auto *fc = heap_.closure(calleeCid);
        if (cc && fc && cc->module_globals && fc->module_globals &&
            cc->module_globals == fc->module_globals) {
          auto &callerFrame = frame_arena_[frame_count_ - 1];
          for (const auto &k : finished.written_globals) {
            auto it = fc->module_globals->find(k);
            if (it != fc->module_globals->end()) {
              globals[k] = it->second;
              // Propagate the key up so a chain A->B->C sees B's writes
              // when A returns (A's own written_globals must include the
              // keys its callees wrote).
              if (std::find(callerFrame.written_globals.begin(), callerFrame.written_globals.end(),
                            k) == callerFrame.written_globals.end()) {
                callerFrame.written_globals.push_back(k);
              }
            }
          }
        }
      }
    }
  }

  closeFrameUpvalues(static_cast<uint32_t>(finished.locals_base),
                     static_cast<uint32_t>(locals.size()));

  if (locals.size() >= finished.locals_base) {
    locals.resize(finished.locals_base);
  }

  // immutable_locals_ stores absolute indices into the locals vector.
  // After returning from a frame and truncating locals, those indices
  // are stale — clear them so the parent frame's val declarations
  // can be re-established on next function entry.
  immutable_locals_.clear();

  // Restore expression stack to the depth at call time, preserving return value
  while (stack.size() > finished.stack_depth) {
    popStack();
  }

  if (current_coroutine_id_ != UINT32_MAX) {
    auto *co = heap_.coroutine(current_coroutine_id_);
    if (co) {
      co->state = GCHeap::Coroutine::Done;
      if (!co->caller_stack.empty()) {
        auto &caller = co->caller_stack.back();
        frame_count_ = caller.frame_count;
        locals = caller.locals;
        immutable_locals_.clear();
        current_coroutine_id_ = caller.coroutine_id;

        if (frame_count_ > 0) {
          currentFrame().ip = caller.ip;
        }

        stack.clear();
        for (auto it = caller.stack.begin(); it != caller.stack.end(); ++it) {
          stack.push_back(*it);
        }

        co->caller_stack.pop_back();
      }
    }
  }

  pushStack(ret);
}

void VM::emitVariableChanged(const std::string &var_name) {
  if (on_var_changed_sync_ && !on_var_changed_busy_.exchange(true)) {
    on_var_changed_sync_(var_name);
    on_var_changed_busy_ = false;
  }
  if (!event_queue_ || !event_queue_->hasHandler(EventType::VAR_CHANGED)) {
    // No reactive-hotkey handler is registered, so this is a pure no-op.
    // Every array/object write fires this (multiple times per container op),
    // and the unconditional debug() flooded the log with hundreds of ms of
    // prints per scheduler tick. Gate the trace behind debug_var_changed so
    // the no-op path stays zero-overhead in normal builds.
    if (debugging::debug_var_changed) {
      ::havel::debug("[VM] emitVariableChanged: '{}' SKIPPED (no handler)", var_name);
    }
    return;
  }
  if (debugging::debug_var_changed) {
    ::havel::debug("[VM] emitVariableChanged: '{}' -> pushing VAR_CHANGED event", var_name);
  }
  uint32_t var_hash = std::hash<std::string>{}(var_name);
  Event change_event(EventType::VAR_CHANGED, var_hash, new std::string(var_name));
  event_queue_->push(change_event);
}

void VM::tickScheduler(bool wait_for_sleepers) {
  auto *sched = scheduler_;
  if (!sched)
    return;
  if (event_queue_) {
    event_queue_->processAll();
  }

  sched->drainDeferredCallbacks(FiberPriority::NORMAL);
  sched->wakeSleepingGoroutines();
  // Async-host-call completions whose waiter was missing at delivery
  // time (resumeExternalWithValue unmatched) are stashed by the
  // scheduler; re-check each tick so a goroutine that parked a moment
  // later still receives its result instead of sleeping forever.
  sched->sweepAbandonedExternals();
  // Drain pending conditional-hotkey var changes. The full
  // processGoroutines loop drains at its tick end (HavelEngine.hpp),
  // but the REPL/hotkey pumps drive tickScheduler — without this, a
  // `plk = true` from a goroutine or a REPL line did not re-arm
  // `when plk` hotkeys until a hotkey getter read or a keypress
  // happened to drain it (repl+script scheduler gap 1).
  drainConditionalHotkeyPending();

  // bc.tick() semantics: a script explicitly advancing the scheduler
  // expects sleeping goroutines to make progress across ticks (the
  // scheduler_goroutine smoke test spawns a sleep(10) worker and
  // asserts completion after 3 ticks). When nothing is runnable but a
  // sleeper has a deadline, wait for the NEAREST deadline once and
  // re-wake, so one tick advances past the sleep instead of returning
  // with the goroutine still parked. The REPL's tickGoroutines keeps
  // wait_for_sleepers=false - its select loop must not block.
  if (wait_for_sleepers && !sched->hasRunnableFibers()) {
    auto next_deadline = sched->nextSleepDeadline();
    if (next_deadline) {
      auto now = std::chrono::steady_clock::now();
      if (*next_deadline > now) {
        std::this_thread::sleep_until(*next_deadline);
      }
      sched->wakeSleepingGoroutines();
    }
  }

  // Execute at most one goroutine per tick so the REPL select loop can
  // process stdin between ticks. Draining ALL runnable goroutines froze the
  // REPL when persistent hotkey or update goroutines kept getting requeued.
  if (!sched->hasRunnableFibers())
    return;
  if (exit_requested_.load())
    return;

  auto *g = sched->pickNext();
  if (!g)
    return;

  // bc.tick can be called from INSIDE running bytecode (e.g. a script's
  // main function). startGoroutineCall clears stack/locals/frames for the
  // fresh goroutine context, which would destroy the CALLER's in-flight
  // frames — after the tick, the outer dispatch loop would see
  // frame_count_ == 0 and silently end the script (rc=0, no continuation).
  // Snapshot the caller's state and restore it after the goroutine ran.
  ExecutionState caller_state = saveState();
  auto restore_caller = [&]() {
    restoreState(caller_state);
    if (caller_state.frame_count > 0) {
      // restoreState does not repin current_chunk; the goroutine may have
      // left a different chunk installed. Repoint at the top restored
      // frame's chunk so the caller resumes in its own code.
      current_chunk = caller_state.frames[caller_state.frame_count - 1].chunk;
    }
  };

  sched->setCurrent(g);

  // Per-slice tick budget. HavelEngine arms this itself for the paths it
  // drives (processGoroutines / processGoroutinesInline); tickScheduler
  // has no such driver, so arm it here: a goroutine body that runs long
  // without suspending (busy loop, long computation, sleep clamped to 0)
  // must not wedge the caller pumping it (REPL pump callback, bc.tick,
  // minimal-mode tick loop). The dispatch loops bare-return at their
  // checkpoints once the budget is armed, and the expiry branch below
  // requeues the goroutine instead of losing it.
  beginFastTick(8 * 8192);
  struct EndDriverTick {
    VM &vm;
    ~EndDriverTick() { vm.endFastTick(); }
  } end_driver_tick{*this};

  if (g->state == Scheduler::GoroutineState::Created) {
    auto result = startGoroutineCall(g->callable, g->locals);
    if (result != VM::GoroutineCallResult::Failed) {
      g->state = Scheduler::GoroutineState::Runnable;
      current_executing_fiber_ = g->fiber;
      runDispatchLoop(0);
      current_executing_fiber_ = nullptr;
    } else {
      g->state = Scheduler::GoroutineState::Done;
      current_executing_fiber_ = nullptr;
    }
  } else if (g->state == Scheduler::GoroutineState::Runnable ||
             g->state == Scheduler::GoroutineState::Running) {
    if (g->update_interval_ms > 0) {
      // Update goroutines restart via startGoroutineCall (fresh each tick)
      auto result = startGoroutineCall(g->callable, g->locals);
      if (result != VM::GoroutineCallResult::Failed) {
        g->state = Scheduler::GoroutineState::Runnable;
        current_executing_fiber_ = g->fiber;
        runDispatchLoop(0);
        current_executing_fiber_ = nullptr;
      } else {
        g->state = Scheduler::GoroutineState::Done;
        if (g->update_callback_id != 0) {
          releaseCallback(g->update_callback_id);
          g->update_callback_id = 0;
        }
      }
    } else {
      // Resumed goroutine (unparked from await/sleep)
      if (g->fiber) {
        loadFiberStatePublic(g->fiber);
        if (g->wait_handle.awaiting_event()) {
          deliverResumeValue(g->wait_handle.type, g->wait_handle.resume_value,
                             g->wait_handle.target_id, g->channel_iter_pending);
          g->wait_handle.clear();
          g->channel_iter_pending = false;
        }
      }
      current_executing_fiber_ = g->fiber;
      runDispatchLoop(0);
      current_executing_fiber_ = nullptr;
    }
  }

  uint8_t lastReason = getLastSuspensionReason();
  void *lastContext = getLastSuspensionContext();
  if (lastReason == 0 && tickBudgetExhausted() && g->fiber) {
    // Budget cutoff mid-body: the goroutine is neither suspended nor done.
    // Save its fiber, put it back in the queue, restore the caller's
    // in-flight state, and return — the next pump continues it.
    saveFiberStatePublic(g->fiber);
    g->state = Scheduler::GoroutineState::Runnable;
    sched->enqueue(g);
    if (sched->current() == g)
      sched->clearCurrent();
    restore_caller();
    return;
  }
  if (lastReason != 0) {
    clearLastSuspension();
    if (g->fiber)
      saveFiberStatePublic(g->fiber);
    using F = SuspensionReason;
    using S = Scheduler::SuspensionReason;
    S schedReason = S::None;
    switch (static_cast<F>(lastReason)) {
    case F::NONE:
      schedReason = S::None;
      break;
    case F::YIELD:
      schedReason = S::None;
      break;
    case F::CHANNEL_RECV:
      schedReason = S::ChannelWait;
      break;
    case F::CHANNEL_SEND:
      schedReason = S::ChannelSendWait;
      break;
    case F::THREAD_JOIN:
      schedReason = S::ThreadWait;
      break;
    case F::TIMER:
      schedReason = S::TimerWait;
      break;
    case F::SLEEP:
      schedReason = S::SleepWait;
      break;
    case F::EXTERNAL:
      schedReason = S::None;
      break;
    case F::HOTKEY_WAIT:
      schedReason = S::HotkeyWait;
      break;
    case F::AWAIT:
      schedReason = S::None;
      break;
    case F::COROUTINE_WAIT:
      schedReason = S::CoroutineWait;
      break;
    default:
      schedReason = S::None;
      break;
    }
    g->state = Scheduler::GoroutineState::Suspended;
    g->suspension_reason.store(schedReason, std::memory_order_release);
    if (g->fiber) {
      g->fiber->state = FiberState::SUSPENDED;
      g->fiber->suspended_reason = static_cast<F>(lastReason);
    }
    if (static_cast<F>(lastReason) == F::SLEEP) {
      auto ms = reinterpret_cast<intptr_t>(lastContext);
      g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
      g->wait_handle.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    }
    // Record WHAT the goroutine is waiting for, not just that it is
    // waiting. The wait_handle is the resume key: the completion path
    // finds a joiner by matching wait_handle.target_id against the id of
    // the goroutine that finished. Without this the waiter's wait_handle
    // stayed NONE, no completion could ever match it, and the joiner
    // stayed suspended forever.
    //
    // Mirrors the equivalent block in ExecutionEngine::processGoroutinesInline.
    {
      std::lock_guard wlock(g->wait_handle_mutex_);
      switch (static_cast<F>(lastReason)) {
      case F::THREAD_JOIN: {
        uint32_t tid = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
        g->wait_handle.type = Scheduler::AwaitableType::THREAD_JOIN;
        g->wait_handle.target_id = tid;
        break;
      }
      case F::CHANNEL_RECV: {
        uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
        g->wait_handle.type = Scheduler::AwaitableType::CHANNEL_RECV;
        g->wait_handle.target_id = ch_id;
        break;
      }
      case F::CHANNEL_SEND: {
        uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
        g->wait_handle.type = Scheduler::AwaitableType::CHANNEL_SEND;
        g->wait_handle.target_id = ch_id;
        break;
      }
      case F::COROUTINE_WAIT: {
        uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
        g->wait_handle.type = Scheduler::AwaitableType::COROUTINE;
        g->wait_handle.target_id = co_id;
        break;
      }
      case F::TIMER: {
        uint32_t timer_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
        g->wait_handle.type = Scheduler::AwaitableType::TIMER_WAIT;
        g->wait_handle.target_id = timer_id;
        break;
      }
      default:
        break;
      }
    }
    if (sched->current() == g)
      sched->clearCurrent();
  } else if (g->update_interval_ms > 0) {
    sched->clearCurrent();
    g->ip = 0;
    g->stack.clear();
    g->locals.clear();
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(g->update_interval_ms);
    {
      std::lock_guard wlock(g->wait_handle_mutex_);
      g->wait_handle.type = Scheduler::AwaitableType::SLEEP;
      g->wait_handle.deadline = deadline;
    }
    g->state = Scheduler::GoroutineState::Suspended;
    g->suspension_reason.store(Scheduler::SuspensionReason::SleepWait, std::memory_order_release);
  } else if (g->persistent) {
    g->state = Scheduler::GoroutineState::Suspended;
    g->suspension_reason = Scheduler::SuspensionReason::HotkeyWait;
    if (g->fiber) {
      g->fiber->state = FiberState::SUSPENDED;
      g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
    }
    if (sched->current() == g)
      sched->clearCurrent();
  } else {
    g->state = Scheduler::GoroutineState::Done;
    if (g->fiber)
      g->fiber->state = FiberState::DONE;
    if (g->update_callback_id != 0) {
      releaseCallback(g->update_callback_id);
      g->update_callback_id = 0;
    }
    // Publish the result and wake anyone parked on a join of this
    // goroutine. bc.tick() drives goroutines through this path, not
    // ExecutionEngine::handleReturned, so without this a joiner stayed
    // suspended forever under bc.tick().
    //
    // The goroutine's return value is the top of the VM operand stack:
    // doReturn() pops it there and nothing else consumes it before this
    // point. The fiber's own stack is NOT authoritative here - this path
    // never saves the fiber back before the completion branch.
    if (sched) {
      Value result = stack.empty() ? Value::makeNull() : stack.back();
      sched->publishCompletion(g, result);
    }
  }

  // Goroutine bookkeeping (fiber save, suspension reasons, scheduler state)
  // is done above against the goroutine's own context. Give the caller back
  // its in-flight frames/stack/locals so it resumes where bc.tick() was
  // invoked from.
  restore_caller();
}

void VM::throwError(const std::string &msg) {
  COMPILER_THROW(msg);
}

Value VM::deepMaterializeStrings(Value value, const BytecodeChunk *chunk) {
  std::unordered_set<uint32_t> visited;
  return deepMaterializeStrings(value, chunk, visited);
}

Value VM::deepMaterializeStrings(Value value, const BytecodeChunk *chunk,
                                 std::unordered_set<uint32_t> &visited) {
  if (!chunk)
    return value;

  if (value.isStringValId()) {
    auto strRef = heap_.allocateString(chunk->getString(value.asStringValId()));
    return Value::makeStringId(strRef.id);
  }

  if (value.isFunctionObjId() && chunk != current_chunk) {
    auto chunk_ref = findOwningChunk(chunk);
    auto closureRef =
        heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = value.asFunctionObjId(),
                                                     .chunk_index = 0,
                                                     .chunk = chunk,
                                                     .chunk_ref = std::move(chunk_ref),
                                                     .module_globals = nullptr,
                                                     .upvalues = {}});
    return Value::makeClosureId(closureRef.id);
  }

  if (value.isObjectId()) {
    auto *obj = heap_.object(value.asObjectId());
    if (!obj)
      return value;
    uint32_t objId = value.asObjectId();
    if (visited.count(objId))
      return value;
    visited.insert(objId);
    std::vector<std::pair<std::string, Value>> entries;
    for (auto &[k, v] : *obj) {
      Value mat_key_v = deepMaterializeStrings(v, chunk, visited);
      entries.emplace_back(k, mat_key_v);
    }
    for (auto &[k, v] : entries) {
      (*obj)[k] = std::move(v);
    }
    return value;
  }

  if (value.isArrayId()) {
    auto *arr = heap_.array(value.asArrayId());
    if (!arr)
      return value;
    uint32_t arrId = value.asArrayId();
    if (visited.count(arrId))
      return value;
    visited.insert(arrId);
    for (auto &elem : *arr) {
      elem = deepMaterializeStrings(elem, chunk, visited);
    }
    return value;
  }

  return value;
}

Value VM::deepWrapModuleFunctions(
    Value value, std::shared_ptr<BytecodeChunk> chunk,
    std::shared_ptr<std::unordered_map<std::string, Value>> moduleGlobals,
    const std::string &canonicalKey, const std::string &fieldPath, int depth,
    std::shared_ptr<std::unordered_set<uint32_t>> visited) {
  if (depth > 64)
    return value;
  // The visited set must outlive this call: the wrapper lambdas registered
  // below capture it and may be invoked long after deepWrapModuleFunctions
  // returned (e.g. from processGoroutines). A stack-local set left a
  // dangling pointer in those lambdas and crashed the VM with SIGSEGV
  // inside unordered_set::count (test_mini_lexer.hv: lx.run() on a Lexer
  // exported from the self-hosted lexer module).
  if (!visited)
    visited = std::make_shared<std::unordered_set<uint32_t>>();
  // Mark wrapping active at the outermost frame so emitVariableChanged can
  // defer conditional-hotkey re-eval (synchronous callFunctionSync from
  // inside a host wrapper wedges the frame; see HavelEngine.hpp).
  struct WrapDepthGuard {
    std::atomic<int> *counter;
    explicit WrapDepthGuard(std::atomic<int> *c) : counter(c) {
      if (counter)
        counter->fetch_add(1);
    }
    ~WrapDepthGuard() {
      if (counter)
        counter->fetch_sub(1);
    }
  };
  WrapDepthGuard wrapGuard{depth == 0 ? &deep_wrap_module_functions_depth_ : nullptr};
  bool suspendedGc = false;
  if (depth == 0) {
    suspendGC();
    suspendedGc = true;
  }
  auto resumeGcGuard = [&]() {
    if (suspendedGc) {
      resumeGC();
      suspendedGc = false;
    }
  };
  if (value.isFunctionObjId() && chunk) {
    uint32_t funcIdx = value.asFunctionObjId();
    const auto *moduleFunc = chunk->getFunction(funcIdx);
    uint32_t paramCount = moduleFunc ? moduleFunc->param_count : 0;
    bool wantsSelf =
        moduleFunc && !moduleFunc->param_names.empty() && moduleFunc->param_names[0] == "self";
    bool isConstructor = wantsSelf && moduleFunc && moduleFunc->name == "init";
    if (isConstructor) {
      wantsSelf = false;
    }
    auto moduleChunk = chunk;
    auto wrapperName = "$module_fn_" + canonicalKey + "_" + fieldPath;
    host_module_wrapper_meta_[wrapperName] = {canonicalKey, fieldPath};
    std::string fnCapturedKey = canonicalKey;
    std::string fnCapturedField = fieldPath;
    imported_module_globals_.push_back(moduleGlobals);
    registerHostFunction(
        wrapperName,
        [this, funcIdx, moduleChunk, paramCount, moduleGlobals, wrapperName, fnCapturedKey,
         fnCapturedField, wantsSelf, depth, visited](const std::vector<Value> &args) -> Value {
          // Pin argument values for the wrapper's duration: same GC-root gap
          // as the $module_closure_ wrapper (see the rationale there). Args
          // held only in this C++ vector are invisible to the root scan, and
          // deepMaterializeStrings below allocates per field.
          std::vector<GCRoot> argRoots;
          argRoots.reserve(args.size());
          for (const auto &argVal : args) {
            argRoots.emplace_back(*this, argVal);
          }
          std::vector<Value> callArgs = args;
          auto *preCheckCallee = moduleChunk->getFunction(funcIdx);
          bool isVariadic = preCheckCallee && preCheckCallee->variadic_param_index != UINT32_MAX;
          // The erase drops a prepended RECEIVER that is not the function's
          // self (e.g. the module object pushed by the member-call path for
          // plain module fns). For CLASS METHODS called through a class
          // instance the first arg IS self - the instance carries __class/
          // __is_class/__struct; erasing it left slot 0 null and every
          // @field access in the method's interval/timeout closures threw
          // "OBJECT_SET expects object container".
          bool firstArgIsSelfInstance = false;
          if (!callArgs.empty() && callArgs[0].isObjectId()) {
            auto *o0 = heap_.object(callArgs[0].asObjectId());
            firstArgIsSelfInstance =
                o0 && (o0->get("__class") != nullptr || o0->get("__is_class") != nullptr ||
                       o0->get("__struct") != nullptr);
          }
          if (!isVariadic && callArgs.size() >= paramCount && paramCount > 0 && wantsSelf &&
              !firstArgIsSelfInstance) {
            callArgs.erase(callArgs.begin());
          }
          auto *savedChunk = current_chunk;
          // Push the caller's globals onto globals_stack_ (move, not copy) and
          // swap ambient to the module map — same discipline as doCall for
          // module closures. The old copy-into-local approach left nothing on
          // globals_stack_, so closures from the MAIN script invoked from the
          // module fn (throttle's `func` argument) could not see script
          // globals: LOAD_GLOBAL 'counter' failed with "Undefined variable"
          // (the LOAD_GLOBAL globals_stack_ fallback had nothing to find).
          // Nested intra-module calls: the same module map is already
          // ambient (identity matches) when this wrapper is invoked from
          // module code. Installing a fresh copy of the shared map cost
          // ~94us per call - module maps carry the full merged stdlib
          // (1600+ entries at self-hosted startup) - and hid in-flight
          // same-module global writes from sibling functions until the
          // nested completion wrote back. The outer frame owns the
          // install and the completion sync; this call shares its
          // ambient. Cross-context calls (identity differs, e.g.
          // launcher -> module) still install. Same discipline as the
          // doCall module-closure path's identity check.
          // use_cache=false: this path's epilogue wholesale
          // move-assigns the ambient into the sidecar before popping,
          // so its frames are flagged !ambient_cached and the pop drops
          // the moved-from map instead of parking it.
          bool wrapper_pushed_globals = installModuleGlobals(moduleGlobals, /*push=*/true,
                                                             /*use_cache=*/false);
          auto savedMirrorId = globals_mirror_object_id_;
          current_chunk = moduleChunk.get();
          const auto *callee = moduleChunk->getFunction(funcIdx);
          if (!callee) {
            // HAVEL_TRACE_WRAPPER=1: identify which null-return branch a
            // module wrapper took (miscompile bisects on the tiered parse).
            if (const char *mw_env = std::getenv("HAVEL_TRACE_WRAPPER");
                mw_env && mw_env[0] == '1') {
              std::fprintf(stderr, "[mw-null] %s reason=no-callee\n", wrapperName.c_str());
            }
            if (wrapper_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            return Value::makeNull();
          }
          size_t base = locals.size();
          size_t savedLocalsSize = base;
          locals.resize(base + callee->local_count, nullptr);
          uint32_t frame_stack_depth = static_cast<uint32_t>(stack.size());
          if (frame_arena_.size() <= frame_count_) {
            CallFrame cf;
            cf.function = callee;
            cf.chunk = moduleChunk.get();
            cf.ip = 0;
            cf.locals_base = base;
            cf.stack_depth = frame_stack_depth;
            // owns_globals stays false: this wrapper pushes/pops
            // globals_stack_ itself. A stale true value (reused arena slot
            // from a suspended wrapper frame) would make the wrapped fn's
            // RET pop a foreign globals_stack_ entry.
            cf.owns_globals = false;
            cf.written_globals.clear();
            cf.defer_stack.clear();
            cf.try_stack.clear();
            frame_arena_.push_back(std::move(cf));
          } else {
            frame_arena_[frame_count_].function = callee;
            frame_arena_[frame_count_].chunk = moduleChunk.get();
            frame_arena_[frame_count_].ip = 0;
            frame_arena_[frame_count_].locals_base = base;
            frame_arena_[frame_count_].stack_depth = frame_stack_depth;
            frame_arena_[frame_count_].owns_globals = false;
            frame_arena_[frame_count_].written_globals.clear();
            frame_arena_[frame_count_].defer_stack.clear();
            frame_arena_[frame_count_].try_stack.clear();
          }
          frame_count_++;
          for (uint32_t i = 0; i < callee->param_count; i++) {
            if (callee->variadic_param_index != UINT32_MAX && i == callee->variadic_param_index) {
              // Variadic parameter: pack remaining args into array
              auto arrRef = heap_.allocateArray();
              auto *arr = heap_.array(arrRef.id);
              for (size_t j = i; j < callArgs.size(); j++) {
                Value argVal = callArgs[j];
                if (savedChunk) {
                  argVal = deepMaterializeStrings(argVal, savedChunk);
                }
                arr->push_back(std::move(argVal));
              }
              locals[base + i] = Value::makeArrayId(arrRef.id);
            } else if (i < callArgs.size()) {
              Value argVal = callArgs[i];
              if (savedChunk) {
                argVal = deepMaterializeStrings(argVal, savedChunk);
              }
              locals[base + i] = std::move(argVal);
            } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
              const auto &dv = callee->default_values[i].value();
              if (dv.isBool() && dv.asBool()) {
                locals[base + i] = Value::makeArrayId(heap_.allocateArray().id);
              } else {
                locals[base + i] = dv;
              }
            } else {
              locals[base + i] = Value::makeNull();
            }
          }
          try {
            if (g_sleep_trace) {
              // fprintf(stderr, "[SLEEPDBG] module_fn_wrapper enter name=%s frames=%zu last=%d\n",
              // wrapperName.c_str(), frame_count_, (int)last_suspension_reason_);
            }
            // Prevent stack overflow from deeply nested module wrapper executions
            int execDepth = module_wrapper_execution_depth_.fetch_add(1);
            if (execDepth >= MAX_MODULE_WRAPPER_EXECUTION_DEPTH) {
              module_wrapper_execution_depth_.fetch_sub(1);
              COMPILER_THROW("Module wrapper execution depth exceeded (max " +
                             std::to_string(MAX_MODULE_WRAPPER_EXECUTION_DEPTH) +
                             "). Possible infinite recursion in module function calls.");
            }
            // The wrapped frame is the one this wrapper pushed; nested module
            // calls may push/peek above it. Capture its index before the loop.
            const size_t wrapped_frame_depth = frame_count_ - 1;
            // Same tick-budget hazard as callFunctionSync (VM.cpp:538): this dispatch is
            // a SYNCHRONOUS nested call, not a time-slice point. The wrapper must
            // hand back a concrete result to the caller, whose ip has already
            // advanced past its CALL. Cutting the wrapped body off mid-flight
            // leaves that frame orphaned - doCall suppresses the result push
            // (budget_unwind_no_result_), so the caller resumes with no operand
            // while the wrapped frame is still live. Measured on
            // ml/scipy.hv minimize: the wrapper unwinds once, the driver
            // requeues the goroutine every tick forever, and the wrapped frame
            // never completes (44 requeues, 0 completions).
            //
            // Only the BUDGET is disarmed. The instruction counter keeps
            // counting: it drives the periodic checkpoints that run GC, the
            // yield callback and the run-wide instruction limit, and resetting
            // it here would stop those from ever firing again.
            //
            // The restore is RAII, not a straight-line assignment: a Havel
            // throw out of the wrapped body unwinds through the catch block
            // below, and a rethrow there would otherwise leave
            // fast_tick_budget_ == 0 for the rest of the process, disabling
            // every later tick preemption (verified: a throwing module call
            // followed by a busy loop never yielded).
            const uint64_t sync_saved_tick_budget = fast_tick_budget_;
            fast_tick_budget_ = 0;
            struct SyncTickBudgetGuard {
              VM *vm;
              uint64_t saved;
              ~SyncTickBudgetGuard() { vm->fast_tick_budget_ = saved; }
            } sync_tick_budget_guard{this, sync_saved_tick_budget};
            runDispatchLoop(wrapped_frame_depth);
            module_wrapper_execution_depth_.fetch_sub(1);
            // The wrapped frame — not the current top frame — owns the
            // caller-map push so the caller scope is restored when it returns.
            //
            // Only a real suspension unwinds from here. The tick budget was
            // disarmed around this dispatch, so tickBudgetExhausted() cannot
            // be true at this point; a budget cutoff would no longer be
            // resumable anyway (see the disarm comment above).
            if (suspension_requested_ || last_suspension_reason_ != 0) {
              // The dispatch loop suspended (e.g. time.sleep inside the
              // module function) and returned as if complete. The fiber
              // machinery saved execution state at that point and resumes by
              // re-entering the dispatch loop directly, so the completion
              // path below must NOT run. The caller's map is ALREADY on
              // globals_stack_ (pushed at entry). Mark the WRAPPED frame as
              // the owner so its eventual RET pops that push and restores the
              // caller's scope. Ambient stays the module map — exactly what
              // the resumed module function sees. No-push nested calls (same
              // module map already ambient) leave nothing to pop: the outer
              // frame's completion restores.
              if (wrapper_pushed_globals && wrapped_frame_depth < frame_count_) {
                frame_arena_[wrapped_frame_depth].owns_globals = true;
              }
              return Value::makeNull();
            }
            if (g_sleep_trace) {
              // fprintf(stderr, "[SLEEPDBG] module_fn_wrapper after-rdl name=%s frames=%zu
              // last=%d\n", wrapperName.c_str(), frame_count_, (int)last_suspension_reason_);
            }
          } catch (...) {
            module_wrapper_execution_depth_.fetch_sub(1);
            if (locals.size() > savedLocalsSize) {
              locals.resize(savedLocalsSize);
            }
            if (wrapper_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            // A throw out of the wrapped body means there is no
            // wrapped-frame result to defer, so the suppression flag must be
            // cleared here, not left to the next beginFastTick. It is otherwise
            // sticky (consumed once, by an arbitrary later host call): the
            // next unrelated host function then has its result push
            // suppressed and the caller receives null - observed as
            // "Attempted to call non-callable value of type null" on a plain
            // local fn() call after a module call throws.
            budget_unwind_no_result_ = false;
            throw;
          }
          if (stack.size() <= frame_stack_depth) {
            // A Havel throw inside the wrapped body transferred to an
            // OUTER try handler: handleScriptThrow already unwound our
            // frames, redirected the outer frame to its catch ip, and
            // truncated the operand stack to the handler's entry depth.
            // A normal completion leaves exactly one result on the
            // stack (the RET push) - at or below the entry depth there
            // is no result to pop, and popping would steal an operand
            // belonging to the outer frame's catch block (observed as
            // "Stack underflow" at the caller's TRY_EXIT; a value was
            // consumed, shifting every catch-stack access after it).
            // Restore this wrapper's context, suppress the CALL site's
            // result push (same mechanism as the budget-cutoff path),
            // and return a placeholder the caller never reads.
            if (locals.size() > savedLocalsSize) {
              locals.resize(savedLocalsSize);
            }
            if (wrapper_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            budget_unwind_no_result_ = true;
            if (const char *mw_env = std::getenv("HAVEL_TRACE_WRAPPER");
                mw_env && mw_env[0] == '1') {
              std::fprintf(stderr, "[mw-null] %s reason=throw-transfer stack=%zu depth=%zu\n",
                           wrapperName.c_str(), stack.size(), frame_count_);
            }
            return Value::makeNull();
          }
          Value result = popStack();
          if (locals.size() > savedLocalsSize) {
            locals.resize(savedLocalsSize);
          }
          if (bc_execute_depth_ == 0) {
            result = deepWrapModuleFunctions(deepMaterializeStrings(result, current_chunk),
                                             moduleChunk, moduleGlobals, fnCapturedKey,
                                             fnCapturedField + "_ret", depth + 1, visited);
          }
          if (wrapper_pushed_globals) {
            // Sync the module sidecar with writes made through the
            // installed ambient, then restore the caller's map. No-push
            // nested calls leave both to the outer frame's completion.
            // MERGE, not wholesale move: the ambient was a copy of the
            // sidecar at entry, and keys added to the sidecar from
            // OUTSIDE this wrapper meanwhile (persistModuleGlobalPublic
            // dual-writes from closure contexts - e.g. pratt's
            // lazily-built BP_TABLE) must survive the completion. The
            // old `*moduleGlobals = std::move(globals)` replaced the
            // map with the stale entry snapshot, dropped those keys,
            // and the next lazy read rebuilt the table into whichever
            // map it saw; a consult racing that rebuild read a
            // half-built table and the tiered self-hosted parse
            // silently mis-associated expressions (acc 469 vs 429 on
            // the 130-line repro).
            for (auto &kv : globals) {
              (*moduleGlobals)[kv.first] = std::move(kv.second);
            }
            popGlobals();
          }
          globals_mirror_object_id_ = savedMirrorId;
          current_chunk = savedChunk;
          return result;
        });
    uint32_t hostIdx = host_function_globals_[wrapperName].asHostFuncId();
    if (wantsSelf) {
      host_function_wants_self_.insert(hostIdx);
    }
    resumeGcGuard();
    return Value::makeHostFuncId(hostIdx);
  }

  if (value.isClosureId() && chunk) {
    uint32_t closureId = value.asClosureId();
    auto *rc = heap_.closure(closureId);
    if (!rc || !rc->chunk) {
      resumeGcGuard();
      return value;
    }
    if (rc->chunk != chunk.get()) {
      resumeGcGuard();
      return value;
    }

    // Pin the closure as a GC root so the host function wrapper
    // can safely reference it by ID across GC cycles.
    uint64_t closureRootId = pinExternalRoot(Value::makeClosureId(closureId), "deepWrap");

    uint32_t funcIdx = rc->function_index;
    const auto *closureFunc = chunk->getFunction(funcIdx);
    bool wantsSelfClosure =
        closureFunc && !closureFunc->param_names.empty() && closureFunc->param_names[0] == "self";
    auto moduleChunk = chunk;
    auto closureGlobals = rc->module_globals ? rc->module_globals : moduleGlobals;
    auto wrapperName = "$module_closure_" + canonicalKey + "_" + fieldPath;
    host_module_wrapper_meta_[wrapperName] = {canonicalKey, fieldPath};
    // Re-wrapping the same module field replaces the host function below,
    // so the previous wrapper's pin is no longer referenced by anything.
    // Overwriting the map entry without releasing it orphaned one external
    // root per re-wrap (the "1 external roots still pinned at VM shutdown"
    // warning on every full-script run).
    if (auto old = host_function_gc_roots_.find(wrapperName);
        old != host_function_gc_roots_.end() && old->second != closureRootId) {
      unpinExternalRoot(old->second);
    }
    host_function_gc_roots_[wrapperName] = closureRootId;
    std::string capturedKey = canonicalKey;
    std::string capturedField = fieldPath;
    registerHostFunction(
        wrapperName,
        [this, closureId, funcIdx, moduleChunk, closureGlobals, wrapperName, capturedKey,
         capturedField, depth, visited](const std::vector<Value> &args) -> Value {
          auto *rc2 = heap_.closure(closureId);
          if (!rc2 || !rc2->chunk)
            return Value::makeNull();

          // Pin argument values for the whole wrapper execution. These args
          // live only in this C++ vector — invisible to the GC's root scan —
          // and deepMaterializeStrings (below) allocates per field, which can
          // trigger a collection. Without pinning, a collection here frees an
          // argument object mid-iteration; its storage is reused by the next
          // allocation and the materialized write-back lands in a foreign
          // object (observed: an /api/status response object's fields
          // overwritten with unrelated values — "clock": "text/css" — after
          // the receiver-injection fix first routed real object args through
          // this wrapper).
          std::vector<GCRoot> argRoots;
          argRoots.reserve(args.size());
          for (const auto &argVal : args) {
            argRoots.emplace_back(*this, argVal);
          }

          auto *savedChunk = current_chunk;
          // Push caller globals and swap ambient to the closure's module
          // map — same push/pop discipline as the $module_fn_ wrapper (see
          // there for rationale). Script closures invoked from the module
          // closure (async_mod.throttle's `func`) need the script map
          // reachable via globals_stack_ or LOAD_GLOBAL 'counter' fails.
          // Same-identity nested calls skip the install (see the
          // $module_fn_ wrapper: ~94us per copy of the 1600+-entry merged
          // module map, and in-flight same-module writes stay visible).
          bool closure_pushed_globals = closureGlobals != globals_identity_;
          if (closure_pushed_globals) {
            pushGlobalsMove();
            globals = *closureGlobals;
            globals_identity_ = closureGlobals;
          }
          auto savedMirrorId = globals_mirror_object_id_;
          current_chunk = moduleChunk.get();

          const auto *callee = moduleChunk->getFunction(funcIdx);
          if (!callee) {
            if (closure_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            return Value::makeNull();
          }

          size_t base = locals.size();
          locals.resize(base + callee->local_count, nullptr);
          uint32_t frame_stack_depth = static_cast<uint32_t>(stack.size());
          // IMPORTANT: owns_globals must be FALSE here. This wrapper pushes
          // the caller's globals onto globals_stack_ at entry and pops it
          // explicitly on completion; the wrapped frame's RET must NOT pop
          // (the suspension path flips owns_globals to true so the RESUMED
          // fn's RET performs the pop). A stale true value in a reused arena
          // slot would pop a foreign globals_stack_ entry — the historic
          // "_atoms_cache undefined" root cause.
          if (frame_arena_.size() <= frame_count_) {
            CallFrame cf;
            cf.function = callee;
            cf.chunk = moduleChunk.get();
            cf.ip = 0;
            cf.locals_base = base;
            cf.closure_id = closureId;
            cf.stack_depth = frame_stack_depth;
            cf.owns_globals = false;
            frame_arena_.push_back(std::move(cf));
          } else {
            frame_arena_[frame_count_].function = callee;
            frame_arena_[frame_count_].chunk = moduleChunk.get();
            frame_arena_[frame_count_].ip = 0;
            frame_arena_[frame_count_].locals_base = base;
            frame_arena_[frame_count_].closure_id = closureId;
            frame_arena_[frame_count_].stack_depth = frame_stack_depth;
            frame_arena_[frame_count_].owns_globals = false;
            frame_arena_[frame_count_].written_globals.clear();
            frame_arena_[frame_count_].defer_stack.clear();
            frame_arena_[frame_count_].try_stack.clear();
          }
          frame_count_++;

          for (uint32_t i = 0; i < callee->param_count; i++) {
            if (callee->variadic_param_index != UINT32_MAX && i == callee->variadic_param_index) {
              auto arrRef = heap_.allocateArray();
              auto *arr = heap_.array(arrRef.id);
              for (size_t j = i; j < args.size(); j++) {
                Value argVal = args[j];
                if (savedChunk) {
                  argVal = deepMaterializeStrings(argVal, savedChunk);
                }
                arr->push_back(std::move(argVal));
              }
              locals[base + i] = Value::makeArrayId(arrRef.id);
            } else if (i < args.size()) {
              Value argVal = args[i];
              if (savedChunk) {
                argVal = deepMaterializeStrings(argVal, savedChunk);
              }
              locals[base + i] = std::move(argVal);
            } else if (i < callee->default_values.size() && callee->default_values[i].has_value()) {
              const auto &dv = callee->default_values[i].value();
              if (dv.isBool() && dv.asBool()) {
                locals[base + i] = Value::makeArrayId(heap_.allocateArray().id);
              } else {
                locals[base + i] = dv;
              }
            } else {
              locals[base + i] = Value::makeNull();
            }
          }

          try {
            if (g_sleep_trace) {
              // fprintf(stderr, "[SLEEPDBG] closure_wrapper enter frames=%zu last=%d\n",
              // frame_count_, (int)last_suspension_reason_);
            }
            // Prevent stack overflow from deeply nested module wrapper executions
            int execDepth = module_wrapper_execution_depth_.fetch_add(1);
            if (execDepth >= MAX_MODULE_WRAPPER_EXECUTION_DEPTH) {
              module_wrapper_execution_depth_.fetch_sub(1);
              COMPILER_THROW("Module wrapper execution depth exceeded (max " +
                             std::to_string(MAX_MODULE_WRAPPER_EXECUTION_DEPTH) +
                             "). Possible infinite recursion in module function calls.");
            }
            const size_t wrapped_frame_depth = frame_count_ - 1;
            // Same tick-budget discipline as the $module_fn_ wrapper: this is
            // a synchronous nested call that must return a concrete result to
            // a caller whose ip already advanced past its CALL. Cutting it off
            // mid-body orphans the wrapped frame. See the comment there. Only
            // the budget is disarmed - the instruction counter keeps counting.
            // The restore is RAII so a Havel throw out of the body cannot leave
            // fast_tick_budget_ == 0 and disable later tick preemption.
            const uint64_t sync_saved_tick_budget = fast_tick_budget_;
            fast_tick_budget_ = 0;
            struct SyncTickBudgetGuard {
              VM *vm;
              uint64_t saved;
              ~SyncTickBudgetGuard() { vm->fast_tick_budget_ = saved; }
            } sync_tick_budget_guard{this, sync_saved_tick_budget};
            runDispatchLoop(wrapped_frame_depth);
            module_wrapper_execution_depth_.fetch_sub(1);
            // Same rule as the $module_fn_ wrapper: only a real suspension unwinds.
            // The tick budget was disarmed around this dispatch, so
            // tickBudgetExhausted() cannot be true here.
            if (suspension_requested_ || last_suspension_reason_ != 0) {
              // Same rule as the $module_fn_ wrapper: a suspension (sleep /
              // yield) must propagate to the CALL site without restoring
              // globals/current_chunk, or the fiber resume would run module
              // code against the caller's globals. The caller's map is already
              // on globals_stack_ (pushed at entry); mark the WRAPPED frame as
              // its owner so its RET pops it. No-push nested calls (same
              // module map already ambient) leave nothing to pop: the outer
              // frame's completion restores.
              if (closure_pushed_globals && wrapped_frame_depth < frame_count_) {
                frame_arena_[wrapped_frame_depth].owns_globals = true;
              }
              return Value::makeNull();
            }
            if (g_sleep_trace) {
              // fprintf(stderr, "[SLEEPDBG] closure_wrapper after-rdl frames=%zu last=%d\n",
              // frame_count_, (int)last_suspension_reason_);
            }
          } catch (...) {
            module_wrapper_execution_depth_.fetch_sub(1);
            if (locals.size() > base) {
              locals.resize(base);
            }
            if (closure_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            // Same as the $module_fn_ twin: the deferred-result suppression
            // flag is sticky and must not survive an unwind, or the next
            // unrelated host call has its result push suppressed.
            budget_unwind_no_result_ = false;
            throw;
          }
          if (stack.size() <= frame_stack_depth) {
            // Exception transfer to an OUTER try handler - see the
            // $module_fn_ wrapper's twin of this guard for the full
            // rationale. No result exists to pop; restore this
            // wrapper's context, suppress the CALL site's result push,
            // and return a placeholder the caller never reads.
            if (locals.size() > base) {
              locals.resize(base);
            }
            if (closure_pushed_globals) {
              popGlobals();
            }
            globals_mirror_object_id_ = savedMirrorId;
            current_chunk = savedChunk;
            budget_unwind_no_result_ = true;
            return Value::makeNull();
          }
          Value result = popStack();
          if (bc_execute_depth_ == 0) {
            result = deepWrapModuleFunctions(deepMaterializeStrings(result, current_chunk),
                                             moduleChunk, closureGlobals, capturedKey,
                                             capturedField + "_ret", depth + 1, visited);
          }
          if (closure_pushed_globals) {
            popGlobals();
          }
          globals_mirror_object_id_ = savedMirrorId;
          current_chunk = savedChunk;
          return result;
        });
    uint32_t hostIdx = host_function_globals_[wrapperName].asHostFuncId();
    if (wantsSelfClosure) {
      host_function_wants_self_.insert(hostIdx);
    }
    // Carry over user-set closure properties (e.g. wrapped.cancel on the
    // debounce closure) so `wrapper.cancel(args)` keeps working after the
    // closure crossed the module export boundary. OBJECT_SET on a HostFuncId
    // stores into hostfunc_properties_[hostIdx], and the closure branch of
    // this function appended its own props to closure_properties_[id] —
    // copy them onto the wrapper's hostfunc properties object.
    {
      auto propIt = closure_properties_.find(closureId);
      if (propIt != closure_properties_.end()) {
        auto *srcProps = heap_.object(propIt->second.id);
        auto &dstRef = hostfunc_properties_[hostIdx];
        if (dstRef.id == 0) {
          dstRef = heap_.allocateObject(true);
        }
        auto *dstProps = heap_.object(dstRef.id);
        if (srcProps && dstProps) {
          for (const auto &[pk, pv] : *srcProps) {
            if (!dstProps->get(pk)) {
              dstProps->set(pk, pv);
            }
          }
        }
      }
    }
    resumeGcGuard();
    return Value::makeHostFuncId(hostIdx);
  }

  if (value.isObjectId()) {
    uint32_t objId = value.asObjectId();
    if (visited->count(objId)) {
      resumeGcGuard();
      return value;
    }
    auto *srcObj = heap_.object(objId);
    if (!srcObj) {
      resumeGcGuard();
      return value;
    }
    bool anyWrapped = false;
    std::vector<std::pair<std::string, Value>> entries;
    entries.reserve(srcObj->size());
    visited->insert(objId);
    for (const auto &[k, v] : *srcObj) {
      Value wrapped = deepWrapModuleFunctions(v, chunk, moduleGlobals, canonicalKey,
                                              fieldPath.empty() ? k : (fieldPath + "." + k),
                                              depth + 1, visited);
      if (!(wrapped == v))
        anyWrapped = true;
      entries.emplace_back(k, std::move(wrapped));
    }
    if (!anyWrapped) {
      visited->erase(objId);
      resumeGcGuard();
      return value;
    }
    ObjectRef copyRef = createHostObject();
    auto *copyObj = heap_.object(copyRef.id);
    for (auto &[k, v] : entries) {
      (*copyObj)[k] = std::move(v);
    }
    visited->erase(objId);
    uint64_t copyRootId = pinExternalRoot(Value::makeObjectId(copyRef.id), "copyObj");
    resumeGcGuard();
    unpinExternalRoot(copyRootId);
    return Value::makeObjectId(copyRef.id);
  }

  if (value.isArrayId()) {
    uint32_t arrId = value.asArrayId();
    if (visited->count(arrId)) {
      resumeGcGuard();
      return value;
    }
    auto *srcArr = heap_.array(arrId);
    if (!srcArr) {
      resumeGcGuard();
      return value;
    }
    bool anyWrapped = false;
    std::vector<Value> elements;
    elements.reserve(srcArr->size());
    visited->insert(arrId);
    for (size_t i = 0; i < srcArr->size(); i++) {
      Value wrapped =
          deepWrapModuleFunctions((*srcArr)[i], chunk, moduleGlobals, canonicalKey,
                                  fieldPath + "[" + std::to_string(i) + "]", depth + 1, visited);
      if (!(wrapped == (*srcArr)[i]))
        anyWrapped = true;
      elements.push_back(std::move(wrapped));
    }
    if (!anyWrapped) {
      visited->erase(arrId);
      resumeGcGuard();
      return value;
    }
    ArrayRef copyRef = createHostArray();
    auto *copyArr = heap_.array(copyRef.id);
    copyArr->reserve(elements.size());
    for (auto &elem : elements) {
      copyArr->push_back(std::move(elem));
    }
    visited->erase(arrId);
    uint64_t copyRootId = pinExternalRoot(Value::makeArrayId(copyRef.id), "copyArr");
    resumeGcGuard();
    unpinExternalRoot(copyRootId);
    return Value::makeArrayId(copyRef.id);
  }

  resumeGcGuard();
  return value;
}

bool VM::isLazyModuleRegistered(const std::string &name) const {
  return lazy_modules_.find(name) != lazy_modules_.end();
}

std::string VM::resolveLazyAliasName(const std::string &name) const {
  for (const auto &[modName, desc] : lazy_modules_) {
    for (const auto &alias : desc.aliases) {
      if (alias == name)
        return modName;
    }
  }
  return {};
}

bool VM::isCallableNamespaceObject(Value value) const {
  // Cycle-breaker predicate (the modules_loading_ escape hatch): a
  // non-empty object whose every entry is CALLABLE - host functions
  // from the native namespace object, plus function/closure exports
  // shadow-merged from the in-flight .hv load (isHostFnNamespaceObject
  // rejects that merged shape because its .hv entries are not host
  // fns; the escape's own contract - callers only invoke entries at
  // runtime, never in __init__ - covers exactly this shape).
  if (!value.isObjectId())
    return false;
  auto *obj = heap_.object(value.asObjectId());
  if (!obj || obj->size() == 0)
    return false;
  bool sawCallable = false;
  for (const auto &[k, v] : *obj) {
    (void)k;
    if (v.isHostFuncId() || v.isFunctionObjId() || v.isClosureId() || v.isBoundMethodId()) {
      sawCallable = true;
    } else if (!v.isObjectId()) {
      // Scalars/strings in the namespace shape mean this is user data,
      // not a module namespace.
      return false;
    }
    // Object entries are permitted as NESTED namespace objects (display
    // re-exports x11; a module namespace carrying another module's
    // namespace is the exact merge shape this predicate serves). Any
    // user data-object coincidence is bounded by the sawCallable
    // requirement below.
  }
  return sawCallable;
}

bool VM::isHostFnNamespaceObject(Value value) const {
  if (!value.isObjectId())
    return false;
  auto *obj = heap_.object(value.asObjectId());
  if (!obj || obj->size() == 0)
    return false;
  // A native namespace is a bag of host functions; it may also carry scalar
  // constants (the `process` namespace exposes the SIG* numbers next to its
  // host functions). Requiring every entry to be a host function made such
  // a namespace look like plain data, and the IMPORT opcode then stopped at
  // it - the same-named .hv module (modules/std/process.hv) never loaded and
  // its exports (capture/runOrThrow/which/exec/output/ok) stayed
  // unreachable. At least one host function is required so a plain
  // data object is never mistaken for a namespace.
  bool sawHostFn = false;
  for (const auto &[k, v] : *obj) {
    (void)k;
    if (v.isHostFuncId()) {
      sawHostFn = true;
      continue;
    }
    if (v.isInt() || v.isDouble() || v.isBool() || v.isStringId() ||
        v.isStringValId())
      continue;
    return false;
  }
  return sawHostFn;
}

void VM::registerLazyModule(const std::string &name, std::function<void(struct VMApi &)> initFn,
                            const std::vector<std::string> &aliases) {
  auto it = lazy_modules_.find(name);
  if (it != lazy_modules_.end()) {
    return;
  }
  lazy_modules_[name] = ModuleDescriptor{name, std::move(initFn), false, aliases};

  auto makeProxy = [&](const std::string &globalName) {
    if (globals.find(globalName) == globals.end()) {
      auto proxyObj = createHostObject();
      auto *obj = heap_.object(proxyObj.id);
      (*obj)["__lazy__"] = Value(true);
      auto nameStr = createRuntimeString(name);
      (*obj)["__module__"] = Value::makeStringId(nameStr.id);
      globals[globalName] = Value::makeObjectId(proxyObj.id);
    }
  };

  makeProxy(name);
  for (const auto &alias : aliases) {
    makeProxy(alias);
  }
}

void VM::activateLazyModule(const std::string &name) {
  auto it = lazy_modules_.find(name);
  if (it == lazy_modules_.end() || it->second.loaded)
    return;
  it->second.loaded = true;
  Value lazyProxy = Value::makeNull();
  GCRoot lazyProxyRoot;
  auto initialProxyIt = globals.find(name);
  if (initialProxyIt != globals.end() && initialProxyIt->second.isObjectId()) {
    auto *proxyObj = heap_.object(initialProxyIt->second.asObjectId());
    auto *lazyFlag = proxyObj ? proxyObj->get("__lazy__") : nullptr;
    if (lazyFlag && lazyFlag->isBool() && lazyFlag->asBool()) {
      lazyProxy = initialProxyIt->second;
      lazyProxyRoot = GCRoot(*this, lazyProxy);
    }
  }
  auto api = VMApi(*this);
  it->second.initFn(api);

  auto postInitIt = globals.find(name);
  if (postInitIt != globals.end() && postInitIt->second.isObjectId()) {
    auto *postInitObj = heap_.object(postInitIt->second.asObjectId());
    if (postInitObj) {
      auto *lazyFlag = postInitObj->get("__lazy__");
      if (!lazyFlag || !lazyFlag->isBool() || !lazyFlag->asBool()) {
        // A Havel source module may have merged exports into the lazy proxy
        // before native initialization replaced it.
        if (lazyProxy.isObjectId() &&
            lazyProxy.asObjectId() != postInitIt->second.asObjectId()) {
          auto *proxyObj = heap_.object(lazyProxy.asObjectId());
          if (proxyObj) {
            for (const auto &[field, value] : *proxyObj) {
              if (field != "__lazy__" && field != "__module__" &&
                  !postInitObj->get(field)) {
                (*postInitObj)[field] = value;
              }
            }
          }
        }
        for (const auto &alias : it->second.aliases) {
          auto aliasIt = globals.find(alias);
          if (aliasIt != globals.end() && aliasIt->second.isObjectId()) {
            auto *aliasObj = heap_.object(aliasIt->second.asObjectId());
            if (aliasObj) {
              auto *alf = aliasObj->get("__lazy__");
              if (alf && alf->isBool() && alf->asBool()) {
                globals[alias] = postInitIt->second;
              }
            }
          }
        }
        moduleLoader_.putCache(name, postInitIt->second);
        pinModuleCacheExports(name, postInitIt->second);
        return;
      }
    }
  }

  // Fallback: initFn did NOT call setGlobal, so build namespace from
  // host_function_globals_. First, collect any extra fields from the surviving
  // proxy object.
  std::vector<std::pair<std::string, Value>> savedFields;
  auto proxyIt = globals.find(name);
  if (proxyIt != globals.end() && proxyIt->second.isObjectId()) {
    auto *proxyObj = heap_.object(proxyIt->second.asObjectId());
    if (proxyObj) {
      auto *lazyFlag = proxyObj->get("__lazy__");
      if (lazyFlag && lazyFlag->isBool() && lazyFlag->asBool()) {
        for (auto &[k, v] : *proxyObj) {
          if (k != "__lazy__" && k != "__module__") {
            savedFields.emplace_back(k, v);
          }
        }
        globals.erase(proxyIt);
      }
    }
  }
  // Build namespace object from host function globals
  std::string prefix = name + ".";
  std::string usPrefix = name + "_";
  std::vector<std::string> aliasPrefixes;
  for (const auto &alias : it->second.aliases) {
    aliasPrefixes.push_back(alias + ".");
  }
  auto matchesPrefix = [&](const std::string &fnName) -> bool {
    if (fnName.rfind(prefix, 0) == 0 || fnName.rfind(usPrefix, 0) == 0)
      return true;
    for (const auto &ap : aliasPrefixes) {
      if (fnName.rfind(ap, 0) == 0)
        return true;
    }
    return false;
  };
  auto extractLocal = [&](const std::string &fnName) -> std::string {
    if (fnName.rfind(prefix, 0) == 0)
      return fnName.substr(prefix.size());
    if (fnName.rfind(usPrefix, 0) == 0)
      return fnName.substr(usPrefix.size());
    for (const auto &ap : aliasPrefixes) {
      if (fnName.rfind(ap, 0) == 0)
        return fnName.substr(ap.size());
    }
    return {};
  };
  bool hasAny = false;
  for (const auto &[fnName, fnVal] : host_function_globals_) {
    if (matchesPrefix(fnName)) {
      hasAny = true;
      break;
    }
  }
  if (hasAny) {
    auto nsRef = createHostObject();
    auto *nsObj = heap_.object(nsRef.id);
    for (auto &[k, v] : savedFields) {
      (*nsObj)[k] = v;
    }
    for (const auto &[fnName, fnVal] : host_function_globals_) {
      std::string localName = extractLocal(fnName);
      if (!localName.empty() && !nsObj->get(localName)) {
        (*nsObj)[localName] = fnVal;
      }
    }
    globals[name] = Value::makeObjectId(nsRef.id);
    for (const auto &alias : it->second.aliases) {
      globals[alias] = Value::makeObjectId(nsRef.id);
    }
  } else if (!savedFields.empty()) {
    auto nsRef = createHostObject();
    auto *nsObj = heap_.object(nsRef.id);
    for (auto &[k, v] : savedFields) {
      (*nsObj)[k] = v;
    }
    globals[name] = Value::makeObjectId(nsRef.id);
  }
}

bool VM::ensureModuleLoaded(const std::string &name) {
  auto it = lazy_modules_.find(name);
  if (it == lazy_modules_.end()) {
    // Check if name is an alias of a registered lazy module
    std::string realName = resolveLazyAliasName(name);
    if (!realName.empty()) {
      return ensureModuleLoaded(realName);
    }
    // Fallback: try dynamic plugin discovery
    if (pluginLoader_) {
      auto plugin = pluginLoader_->loadModulePlugin(name);
      if (plugin) {
        VMApi api(*this);
        // The scope tells the VM that the objects the plugin publishes are
        // that module's namespace, so an unknown member on them raises
        // instead of resolving to null.
        HostModuleScope scope(*this, name);
        plugin->register_fn(static_cast<void *>(&api));
        auto git = globals.find(name);
        if (git != globals.end()) {
          moduleLoader_.putCache(name, git->second);
          pinModuleCacheExports(name, git->second);
        }
        return true;
      }
    }
    return false;
  }
  if (it->second.loaded) {
    auto git = globals.find(name);
    if (git != globals.end() && git->second.isObjectId()) {
      auto *obj = heap_.object(git->second.asObjectId());
      if (obj) {
        auto *lf = obj->get("__lazy__");
        if (lf && lf->isBool() && lf->asBool()) {
          Value cached;
          if (moduleLoader_.getCached(name, &cached) && cached.isObjectId()) {
            git->second = cached;
            for (const auto &alias : it->second.aliases) {
              globals[alias] = cached;
            }
          }
        }
      }
    }
    return true;
  }
  activateLazyModule(name);
  auto git = globals.find(name);
  if (git != globals.end()) {
    moduleLoader_.putCache(name, git->second);
    pinModuleCacheExports(name, git->second);
    auto modIt = lazy_modules_.find(name);
    if (modIt != lazy_modules_.end()) {
      for (const auto &alias : modIt->second.aliases) {
        auto aliasIt = globals.find(alias);
        bool isProxy = false;
        if (aliasIt != globals.end() && aliasIt->second.isObjectId()) {
          auto *obj = heap_.object(aliasIt->second.asObjectId());
          if (obj) {
            auto *lf = obj->get("__lazy__");
            isProxy = (lf && lf->isBool() && lf->asBool());
          }
        }
        if (aliasIt == globals.end() || isProxy) {
          globals[alias] = git->second;
        }
      }
    }
  }
  return true;
}

// Thread-safe module loading entry: if another goroutine is loading the same
// module, wait for it to finish and return true (caller should use cache).
bool VM::enterModuleLoading(const std::string &canonicalKey) {
  std::unique_lock lock(modules_loading_mutex_);
  while (modules_loading_.count(canonicalKey)) {
    // Another goroutine is loading this module. Wait for it to finish.
    modules_loading_cv_.wait_for(lock, std::chrono::seconds(30));
  }
  // Check if it appeared in cache while we waited
  if (moduleLoader_.isCached(canonicalKey)) {
    return true; // caller should use cache
  }
  modules_loading_.insert(canonicalKey);
  return false;
}

void VM::moduleLoadDone(const std::string &canonicalKey) {
  {
    std::lock_guard lock(modules_loading_mutex_);
    modules_loading_.erase(canonicalKey);
  }
  modules_loading_cv_.notify_all();
}

Value VM::loadModule(const std::string &path) {
  ::havel::debug("[VM] loadModule: {}", path);
  // Local variables needed by all return paths
  std::shared_ptr<std::unordered_map<std::string, Value>> moduleGlobalsSnapshot;
  std::unordered_set<std::string> saved_immutable_globals = immutable_globals_;
  uint32_t old_mirror_id = globals_mirror_object_id_;
  Value old_g = globals["_G"];

  // Re-point closures stored in `globals` and the module's exports object so
  // their module_globals refers to the cached snapshot. Only touch closures
  // owned by THIS module's chunk: `globals` is the shared VM global map that
  // accumulates closures from every loaded module, and the exports object is
  // built from that same shared map, so foreign closures can appear here.
  // Re-pointing a foreign closure would make it resolve its globals against
  // the wrong module's snapshot (e.g. emitter's emitError resolving against
  // debug's map) and fail at LOAD_GLOBAL time.
  auto fixupCachedClosures =
      [&](const std::string &moduleKey, Value exportsVal,
          const std::shared_ptr<std::unordered_map<std::string, Value>> &cachedGlobals) {
        std::shared_ptr<BytecodeChunk> ownChunk;
        auto ownIt = module_chunks_.find(moduleKey);
        if (ownIt != module_chunks_.end())
          ownChunk = ownIt->second;
        if (!ownChunk)
          return; // cannot verify ownership, leave closures untouched
        // Register as the chunk's authoritative module map (mirrors the
        // first-load registration): closures with a stale/null
        // module_globals resolve through moduleGlobalsForChunk.
        module_globals_by_chunk_[ownChunk.get()] = cachedGlobals;

        for (auto &[func_name, func_val] : globals) {
          if (!func_val.isClosureId())
            continue;
          auto *closure = heap_.closure(func_val.asClosureId());
          if (!closure || !closure->module_globals)
            continue;
          if (closure->chunk != ownChunk.get())
            continue;
          auto it = cachedGlobals->find(func_name);
          if (it != cachedGlobals->end() && it->second.isClosureId() &&
              it->second.asClosureId() == func_val.asClosureId()) {
            // HAVEL_TRACE_WRAPPER=1: cache-restore re-pointing changes which
            // sidecar map a closure reads - a stale cached map (missing
            // lazily-built state like pratt's BP_TABLE) makes subsequent
            // global reads miss and re-run the lazy build.
            if (const char *mw_env = std::getenv("HAVEL_TRACE_WRAPPER");
                mw_env && mw_env[0] == '1') {
              std::fprintf(stderr, "[fixup] %s repoint %s\n", moduleKey.c_str(), func_name.c_str());
            }
            closure->module_globals = cachedGlobals;
          }
        }

        if (exportsVal.isObjectId()) {
          auto *exportsObj = heap_.object(exportsVal.asObjectId());
          if (exportsObj) {
            for (auto &[name, val] : *exportsObj) {
              if (!val.isClosureId())
                continue;
              auto *closure = heap_.closure(val.asClosureId());
              if (!closure || !closure->module_globals)
                continue;
              if (closure->chunk != ownChunk.get())
                continue;
              auto it = cachedGlobals->find(name);
              if (it != cachedGlobals->end() && it->second.isClosureId() &&
                  it->second.asClosureId() == val.asClosureId()) {
                closure->module_globals = cachedGlobals;
              }
            }
          }
        }
      };

  // Resolve canonical cache key early so all cache operations use the same key
  // regardless of whether the module is referenced via relative or absolute path.
  std::string canonicalKey = moduleLoader_.canonicalizePath(path, current_script_dir_);
  if (canonicalKey.empty()) {
    canonicalKey = path; // fallback to original path if resolution fails
  }

  // Check cache via canonical ModuleLoader
  if (moduleLoader_.isCached(canonicalKey)) {
    Value cachedVal;
    std::shared_ptr<std::unordered_map<std::string, Value>> cachedGlobals;
    if (moduleLoader_.getCached(canonicalKey, &cachedVal)) {
      moduleLoader_.getCachedGlobals(path, &cachedGlobals);

      if (cachedGlobals) {
        // Do NOT restore cached globals to caller's globals - module internals
        // (like 'flags' in debug.hv) are only accessible via the module's
        // closures' module_globals, not via the caller's globals.
        // Just update the module's OWN closures' module_globals to point to
        // the cached globals.
        auto resolvedB1 = moduleLoader_.resolve(path, current_script_dir_);
        std::string keyB1 = resolvedB1 ? resolvedB1->canonicalPath : path;
        fixupCachedClosures(keyB1, cachedVal, cachedGlobals);
      }
    }
    return cachedVal;
  }

  // Check for lazy module (like bytecodeBuilder) BEFORE native plugin check
  auto lazyIt = lazy_modules_.find(path);
  if (lazyIt == lazy_modules_.end()) {
    // `path` may be an alias of a registered lazy module (e.g. `use cfg`
    // where the plugin registers as "config" with aliases cfg/conf). Without
    // this check the proxy global exists but loadModule throws
    // "Module not found" because the native leg searches for
    // havel_mod_cfg.so, which does not exist (the file is
    // havel_mod_config.so).
    // Guard: alias-named plugins must not shadow Havel source modules —
    // the log plugin's "debug" alias would otherwise hijack `use debug`
    // (modules/lang/debug.hv) and hand the compiler the wrong exports.
    bool aliasHasSource = false;
    if (!native_plugin_in_progress_.count(path)) {
      auto resolvedPre = moduleLoader_.resolve(path, current_script_dir_);
      aliasHasSource =
          resolvedPre && (resolvedPre->type == ModuleLoader::ResolvedModule::BytecodeCache ||
                          resolvedPre->type == ModuleLoader::ResolvedModule::UserSource ||
                          resolvedPre->type == ModuleLoader::ResolvedModule::StdlibSource);
    }
    if (!aliasHasSource) {
      std::string realName = resolveLazyAliasName(path);
      if (!realName.empty()) {
        lazyIt = lazy_modules_.find(realName);
        if (lazyIt != lazy_modules_.end()) {
          if (!lazyIt->second.loaded)
            activateLazyModule(realName);
          // activateLazyModule caches exports under the real module name
          Value cachedVal;
          if (moduleLoader_.getCached(realName, &cachedVal)) {
            return cachedVal;
          }
        }
      }
    }
  }
  if (lazyIt != lazy_modules_.end() && !lazyIt->second.loaded) {
    activateLazyModule(path);
    // After activation, the module should be cached
    if (moduleLoader_.isCached(canonicalKey)) {
      Value cachedVal;
      std::shared_ptr<std::unordered_map<std::string, Value>> cachedGlobals;
      if (moduleLoader_.getCached(canonicalKey, &cachedVal)) {
        return cachedVal;
      }
    }
  }

  // Global objects marked __module_object win over the .hv wrapper for
  // their basename. config registers `config.<fn>` host functions AND a
  // same-basename vivified object carrying section sub-objects, then
  // marks it; scripts bind `use "std/config" as cfg` to whatever
  // loadModule returns and their member access (cfg.Gaming.Classes)
  // needs the SECTION OBJECTS. The .hv wrapper (modules/std/config.hv)
  // only re-exports functions - binding it left cfg.Gaming a
  // marker-only shell (v0.3.8 A/B: the old binary bound the host
  // object). The marker is explicit because plugin objects that merely
  // carry private fns while the public API lives in an .hv sidecar
  // (bit, math_native, log, random) MUST keep the normal module path -
  // binding those objects regressed bit.arshift to null in the smoke
  // suite (block-only bisect leg, Oct 31).
  {
    std::filesystem::path pBase(path);
    std::string modBasename = pBase.stem().string();
    auto gObjIt = globals.find(modBasename);
    if (gObjIt != globals.end() && gObjIt->second.isObjectId()) {
      bool isModuleObject = false;
      if (auto *objEntry = heap_.object(gObjIt->second.asObjectId())) {
        if (auto *marker = objEntry->get("__module_object"))
          isModuleObject = marker->isBool() && marker->asBool();
      }
      if (isModuleObject) {
        Value globalExports = gObjIt->second;
        moduleLoader_.putCache(canonicalKey, globalExports);
        pinModuleCacheExports(canonicalKey, globalExports);
        return globalExports;
      }
    }
  }

  // Check for eager plugin functions registered in host_function_globals_ BEFORE native plugin
  // check. Eager plugins (registered via HAVEL_MODULE_PLUGIN_EAGER) register their functions in
  // host_function_globals_ during VM init with prefix "moduleName." (e.g., "ffi.open").
  // These must be handled before the native plugin check to avoid "library not found" errors
  // for modules like "ffi" that are eager plugins, not shared libraries.
  std::string prefix = path + ".";
  std::string usPrefix = path + "_";
  bool hasEagerPluginFunctions = false;
  for (const auto &[name, value] : host_function_globals_) {
    if (name.rfind(prefix, 0) == 0 || name.rfind(usPrefix, 0) == 0) {
      hasEagerPluginFunctions = true;
      break;
    }
  }

  // Check native modules FIRST (before Havel module resolution)
  // This ensures native modules like "time" take precedence over .hvc files
  // But skip native plugin check if:
  // 1. The module has eager plugin functions registered in host_function_globals_
  // 2. The module exists as a Havel module (has .hvc/.hv)
  // 3. This is a registered lazy module (like bytecodeBuilder)
  bool skipNativePluginCheck = hasEagerPluginFunctions;
  if (!skipNativePluginCheck && context_ && context_->modules) {
    // Quick check: does this module exist as a Havel module in self-hosted path?
    // If so, skip native plugin check to avoid "library not found" spam
    if (!native_plugin_in_progress_.count(path)) {
      auto resolved = moduleLoader_.resolve(path, current_script_dir_);
      if (resolved && (resolved->type == ModuleLoader::ResolvedModule::BytecodeCache ||
                       resolved->type == ModuleLoader::ResolvedModule::UserSource ||
                       resolved->type == ModuleLoader::ResolvedModule::StdlibSource)) {
        skipNativePluginCheck = true;
      }
    }
  }
  // Also skip native plugin check if this is a registered lazy module
  if (!skipNativePluginCheck && lazy_modules_.count(path) > 0) {
    skipNativePluginCheck = true;
  }
  if (!skipNativePluginCheck && context_ && context_->modules &&
      !native_plugin_in_progress_.count(path)) {
    auto pluginOpt = context_->modules->extensionLoader().loadModulePlugin(path);
    if (pluginOpt) {
      auto plugin = *pluginOpt;
      auto exportsObj = createHostObject();
      auto *obj = heap_.object(exportsObj.id);
      if (obj) {
        compiler::VMApi api(*this);
        // Guard against reentrant registration: eager plugins call
        // vm.loadModule("<own name>") from within register_fn, which would
        // otherwise re-enter this branch and recurse forever.
        native_plugin_in_progress_.insert(path);
        try {
          plugin.register_fn(static_cast<void *>(&api));
        } catch (...) {
          native_plugin_in_progress_.erase(path);
          throw;
        }
        native_plugin_in_progress_.erase(path);

        // Collect exports from global namespace (functions with module prefix)
        std::string prefix = path + ".";
        std::string usPrefix = path + "_";
        for (const auto &[name, value] : host_function_globals_) {
          std::string localName;
          if (name.rfind(prefix, 0) == 0) {
            localName = name.substr(prefix.size());
          } else if (name.rfind(usPrefix, 0) == 0) {
            localName = name.substr(usPrefix.size());
          }
          if (!localName.empty() && !obj->get(localName)) {
            (*obj)[localName] = value;
          }
        }

        Value exports = Value::makeObjectId(exportsObj.id);
        moduleLoader_.putCache(canonicalKey, exports);
        pinModuleCacheExports(canonicalKey, exports);
        return exports;
      }
    }
  }

  // Resolve the module path
  auto resolved = moduleLoader_.resolve(path, current_script_dir_);
  if (resolved) {
    // Check cache by resolved path
    if (moduleLoader_.isCached(canonicalKey)) {
      Value cachedVal;
      std::shared_ptr<std::unordered_map<std::string, Value>> cachedGlobals;
      if (moduleLoader_.getCached(canonicalKey, &cachedVal)) {
        moduleLoader_.getCachedGlobals(canonicalKey, &cachedGlobals);
        if (cachedGlobals) {
          // Do NOT restore cached globals to caller's globals - module
          // internals are only accessible via closures' module_globals
          fixupCachedClosures(canonicalKey, cachedVal, cachedGlobals);
        }
        Value exports = cachedVal;
        // Also cache under the canonical key for faster lookup next time
        moduleLoader_.putCache(canonicalKey, exports);
        pinModuleCacheExports(canonicalKey, exports);
        return exports;
      }
    }
  }

  // Handle cached modules (already loaded in this VM session)
  if (resolved && resolved->type == ModuleLoader::ResolvedModule::Cached) {
    Value cachedVal;
    if (moduleLoader_.getCached(canonicalKey, &cachedVal)) {
      moduleLoader_.putCache(canonicalKey, cachedVal);
      pinModuleCacheExports(canonicalKey, cachedVal);
      return cachedVal;
    }
    // Cache entry exists but getCached failed - fall through to reload
  }

  if (!resolved) {
    // FIRST: Check if eager plugins have already registered functions for this module.
    // Eager plugins (like FFI) register during VM init, before any module loading.
    // This must come BEFORE lazy module fallback to avoid returning a lazy proxy.
    std::string prefix = path + ".";
    std::string usPrefix = path + "_";
    bool hasNamespace = false;
    for (const auto &[name, value] : host_function_globals_) {
      if (name.rfind(prefix, 0) == 0 || name.rfind(usPrefix, 0) == 0) {
        hasNamespace = true;
        break;
      }
    }
    if (hasNamespace || (context_ && context_->modules && context_->modules->loadModule(path))) {
      auto exportsObj = createHostObject();
      auto *obj = heap_.object(exportsObj.id);
      for (const auto &[name, value] : host_function_globals_) {
        std::string localName;
        if (name.rfind(prefix, 0) == 0) {
          localName = name.substr(prefix.size());
        } else if (name.rfind(usPrefix, 0) == 0) {
          localName = name.substr(usPrefix.size());
        }
        if (!localName.empty() && !obj->get(localName)) {
          (*obj)[localName] = value;
        }
      }
      Value exports = Value::makeObjectId(exportsObj.id);
      moduleLoader_.putCache(canonicalKey, exports);
      pinModuleCacheExports(canonicalKey, exports);
      return exports;
    }

    // Check lazy modules — activate if registered (fallback for modules not registered as eager
    // plugins)
    auto lazyIt = lazy_modules_.find(path);
    if (lazyIt != lazy_modules_.end()) {
      activateLazyModule(path);
      auto it = globals.find(path);
      if (it != globals.end()) {
        moduleLoader_.putCache(canonicalKey, it->second);
        pinModuleCacheExports(canonicalKey, it->second);
        return it->second;
      }
    }

    if (context_ && context_->modules && context_->modules->loadModule(path)) {
      auto exportsObj = createHostObject();
      auto *obj = heap_.object(exportsObj.id);
      for (const auto &[name, value] : host_function_globals_) {
        std::string localName;
        if (name.rfind(prefix, 0) == 0) {
          localName = name.substr(prefix.size());
        } else if (name.rfind(usPrefix, 0) == 0) {
          localName = name.substr(usPrefix.size());
        }
        if (!localName.empty() && !obj->get(localName)) {
          (*obj)[localName] = value;
        }
      }
      Value exports = Value::makeObjectId(exportsObj.id);
      moduleLoader_.putCache(canonicalKey, exports);
      pinModuleCacheExports(canonicalKey, exports);
      return exports;
    }
    // Fallback: try modules/ directory relative to executable
    {
      std::filesystem::path modulesPath;
      std::error_code ec;
      auto exePath = std::filesystem::read_symlink("/proc/self/exe", ec);
      if (!ec && !exePath.empty()) {
        modulesPath = exePath.parent_path() / ".." / "modules" / (path + ".hv");
      } else {
        modulesPath = std::filesystem::path("modules") / (path + ".hv");
      }
      if (std::filesystem::exists(modulesPath, ec)) {
        resolved = ModuleLoader::ResolvedModule{
            ModuleLoader::ResolvedModule::UserSource,
            std::filesystem::canonical(modulesPath, ec).string(), path, ""};
      }
    }
    if (!resolved) {
      COMPILER_THROW("Module not found: " + path);
    }
  }

  // Thread-safe module loading entry. Circular dep detection: if another
  // goroutine is already loading this module, one of us must yield. We
  // throw rather than deadlock — cooperative scheduling means the loader
  // will finish once we return control.
  bool shouldUseCache = false;
  {
    std::lock_guard lock(modules_loading_mutex_);
    if (modules_loading_.count(canonicalKey)) {
      shouldUseCache = moduleLoader_.isCached(canonicalKey);
      if (!shouldUseCache) {
        // Same-name cycle through a host-fn namespace (protocols <->
        // display): the outer load shadow-merges its module exports INTO
        // that very object, so handing it out here is safe — the importer
        // binds a namespace that gets the .hv fns once the outer load
        // completes (callers only invoke them at runtime, not in __init__).
        Value cycleNamespace;
        if (findGlobalValueByName(path, &cycleNamespace) &&
            isCallableNamespaceObject(cycleNamespace)) {
          return cycleNamespace;
        }
        COMPILER_THROW("Circular dependency detected: " + path);
      }
    } else {
      modules_loading_.insert(canonicalKey);
    }
  }
  if (shouldUseCache) {
    Value cachedVal;
    if (moduleLoader_.getCached(canonicalKey, &cachedVal)) {
      moduleLoader_.putCache(canonicalKey, cachedVal);
      pinModuleCacheExports(canonicalKey, cachedVal);
      return cachedVal;
    }
    COMPILER_THROW("Circular dependency detected: " + path);
  }

  // NativeExtension: load havel_mod_<name>.so via plugin loader
  if (resolved->type == ModuleLoader::ResolvedModule::NativeExtension) {
    std::string modName = resolved->moduleName;
    bool registered = false;

    // Try plugin loader (uses havel_mod_<name>.so ABI validation)
    if (pluginLoader_) {
      auto plugin = pluginLoader_->loadModulePlugin(modName);
      if (plugin) {
        VMApi api(*this);
        plugin->register_fn(static_cast<void *>(&api));
        registered = true;
      }
    }

    // Fallback: dlopen directly and call havel_module_register
    if (!registered) {
      void *handle = dlopen(resolved->canonicalPath.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (handle) {
        using InfoFn = const HavelModuleABI *(*)(void);
        InfoFn info_fn = reinterpret_cast<InfoFn>(dlsym(handle, "havel_module_info"));
        if (info_fn) {
          const HavelModuleABI *abi = info_fn();
          // Build identity: reject plugins compiled against different ABI
          // headers; their inlined host-VM code corrupts memory.
          static const char *vm_host_id = HAVEL_MODULE_BUILD_ID_STR(HAVEL_MODULE_BUILD_ID);
          const char *plugin_id = abi ? abi->build_id : nullptr;
          if (abi && (!plugin_id || strcmp(plugin_id, vm_host_id) != 0)) {
            std::cerr << "VM: build id mismatch for plugin " << resolved->canonicalPath
                      << " (plugin " << (plugin_id ? plugin_id : "(none)") << ", host "
                      << vm_host_id << ") - stale plugin, rebuild it" << std::endl;
            dlclose(handle);
          } else if (abi && abi->abi_version >= 1 && abi->abi_version <= HAVEL_MODULE_ABI_VERSION &&
                     abi->register_fn) {
            VMApi api(*this);
            abi->register_fn(static_cast<void *>(&api));
            registered = true;
          }
        }
      }
    }

    if (!registered) {
      moduleLoadDone(canonicalKey);
      COMPILER_THROW("Failed to load native extension: " + resolved->canonicalPath);
    }

    // Build exports object from registered host function globals
    std::string prefix = modName + ".";
    std::string usPrefix = modName + "_";
    auto exportsObj = createHostObject();
    auto *obj = heap_.object(exportsObj.id);
    for (const auto &[fnName, fnVal] : host_function_globals_) {
      std::string localName;
      if (fnName.rfind(prefix, 0) == 0) {
        localName = fnName.substr(prefix.size());
      } else if (fnName.rfind(usPrefix, 0) == 0) {
        localName = fnName.substr(usPrefix.size());
      }
      if (!localName.empty() && !obj->get(localName)) {
        (*obj)[localName] = fnVal;
      }
    }
    Value exports = Value::makeObjectId(exportsObj.id);

    // Also check if the module set a global directly (e.g.,
    // api.setGlobal("ffi", obj))
    auto git = globals.find(modName);
    if (git != globals.end() && git->second.isObjectId()) {
      auto *existingObj = heap_.object(git->second.asObjectId());
      if (existingObj) {
        // Merge host function globals into the existing object
        for (const auto &[fnName, fnVal] : host_function_globals_) {
          std::string localName;
          if (fnName.rfind(prefix, 0) == 0)
            localName = fnName.substr(prefix.size());
          else if (fnName.rfind(usPrefix, 0) == 0)
            localName = fnName.substr(usPrefix.size());
          if (!localName.empty() && !existingObj->get(localName)) {
            (*existingObj)[localName] = fnVal;
          }
        }
        exports = git->second;
      }
    } else {
      globals[modName] = exports;
    }

    moduleLoader_.putCache(canonicalKey, exports);
    pinModuleCacheExports(canonicalKey, exports);
    moduleLoadDone(canonicalKey);
    return exports;
  }

  std::string prev_script_dir = current_script_dir_;
  std::shared_ptr<BytecodeChunk> chunk;

  // Cache paths for globals serialization
  std::string cacheSrcPath, cacheBcPath;
  if (resolved->type == ModuleLoader::ResolvedModule::BytecodeCache) {
    cacheBcPath = resolved->canonicalPath;
    cacheSrcPath = resolved->sourcePath;
  } else {
    cacheSrcPath = resolved->canonicalPath;
  }

  if (resolved->type == ModuleLoader::ResolvedModule::BytecodeCache) {
    // Load pre-compiled .hvc bytecode
    std::ifstream file(resolved->canonicalPath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
      moduleLoadDone(canonicalKey);
      COMPILER_THROW("Failed to open bytecode file: " + resolved->canonicalPath);
    }
    std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    ValueSerializer serializer;
    std::string loadFailure;
    auto deserialized = serializer.loadChunk(resolved->canonicalPath, 65536, &loadFailure);
    if (!deserialized) {
      // The cached .hvc can't be served (e.g. bytecode format drift between
      // versions, or the entry's embedded identity disagrees with the
      // source it names). Drop the stale cache and recompile from source so
      // a bad cache never hard-fails the import. The source-compile path
      // writes a fresh cache, so the module self-heals on the next run.
      ::havel::debug("[BC-CACHE] deserialize failed ({}), recompiling from source: {}",
                     loadFailure.empty() ? "unknown" : loadFailure, resolved->canonicalPath);
      std::error_code removeEc;
      std::filesystem::remove(resolved->canonicalPath, removeEc);
      auto reResolved = moduleLoader_.resolve(path, prev_script_dir);
      if (reResolved && reResolved->type != ModuleLoader::ResolvedModule::BytecodeCache) {
        resolved = std::move(*reResolved);
        goto load_from_source;
      }
      moduleLoadDone(canonicalKey);
      COMPILER_THROW("Failed to load bytecode: " + resolved->canonicalPath);
    }
    chunk = std::make_shared<BytecodeChunk>(std::move(*deserialized));

    // Post-deserialization invariant check: every FunctionObjId constant and
    // instruction operand must fall within this chunk's function count.
    for (size_t i = 0; i < chunk->getFunctionCount(); ++i) {
      const BytecodeFunction *func = chunk->getFunction(i);
      if (!func)
        continue;
      for (size_t ci = 0; ci < func->constants.size(); ++ci) {
        const auto &c = func->constants[ci];
        if (c.isFunctionObjId() && c.asFunctionObjId() >= chunk->getFunctionCount()) {
          moduleLoadDone(canonicalKey);
          COMPILER_THROW("Corrupt .hvc: function constant[" + std::to_string(ci) +
                         "] has FunctionObjId " + std::to_string(c.asFunctionObjId()) +
                         " but chunk only has " + std::to_string(chunk->getFunctionCount()) +
                         " functions");
        }
      }
      for (size_t di = 0; di < func->default_values.size(); ++di) {
        const auto &dv = func->default_values[di];
        if (dv.has_value() && dv->isFunctionObjId() &&
            dv->asFunctionObjId() >= chunk->getFunctionCount()) {
          moduleLoadDone(canonicalKey);
          COMPILER_THROW("Corrupt .hvc: function default_value[" + std::to_string(di) +
                         "] has FunctionObjId " + std::to_string(dv->asFunctionObjId()) +
                         " but chunk only has " + std::to_string(chunk->getFunctionCount()) +
                         " functions");
        }
      }
      for (size_t ii = 0; ii < func->instructions.size(); ++ii) {
        for (size_t oi = 0; oi < func->instructions[ii].operands.size(); ++oi) {
          const auto &op = func->instructions[ii].operands[oi];
          if (op.isFunctionObjId() && op.asFunctionObjId() >= chunk->getFunctionCount()) {
            moduleLoadDone(canonicalKey);
            COMPILER_THROW("Corrupt .hvc: instruction[" + std::to_string(ii) + "] operand[" +
                           std::to_string(oi) + "] has FunctionObjId " +
                           std::to_string(op.asFunctionObjId()) + " but chunk only has " +
                           std::to_string(chunk->getFunctionCount()) + " functions");
          }
        }
      }
    }

    // Do NOT rewrite FunctionObjId constants into load-time closures here.
    // The rewrite bakes concrete heap closure ids into the chunk's constants;
    // the tier-1 lowering embeds constant values as immediates, so compiled
    // code carries a heap id captured at module-load time, and the tiered
    // self-hosted parse corrupted deterministically on warm .hvc caches
    // (fresh-compiled modules keep the funcobj form and never fail; warm
    // runs failed 5/6 with "Unexpected token" cascades and null callees).
    // Intra-module funcobj constants resolve correctly at call time: the
    // interpreter's current_chunk and the JIT entry both point at the
    // callee's own chunk, so doCall's FunctionObjId path binds the right
    // function. Cross-chunk binding for REPL/persistent chunks stays in
    // bc.execute_persistent (its own globals rewrite). Escape hatch:
    // HAVEL_HVC_CLOSURE_CONSTS=1 restores the old rewrite for bisecting.
    const bool hvc_closure_consts = std::getenv("HAVEL_HVC_CLOSURE_CONSTS") != nullptr;
    for (size_t i = 0; i < chunk->getFunctionCount() && hvc_closure_consts; ++i) {
      BytecodeFunction *func = chunk->getFunctionMutable(i);
      if (!func)
        continue;
      for (size_t ci = 0; ci < func->constants.size(); ++ci) {
        auto &constant = func->constants[ci];
        if (constant.isFunctionObjId()) {
          uint32_t fnIdx = constant.asFunctionObjId();
          auto closureRef = heap_.allocateClosure(
              GCHeap::RuntimeClosure{.function_index = constant.asFunctionObjId(),
                                     .chunk_index = 0,
                                     .chunk = chunk.get(),
                                     .chunk_ref = chunk,
                                     .module_globals = nullptr,
                                     .upvalues = {}});
          constant = Value::makeClosureId(closureRef.id);
          if (func->name == "skipWhitespace" && ci == 0) {
            // std::cerr << "[DBG-HVC] fn[" << i << "]=" << func->name
            //           << " const[" << ci << "] fnIdx=" << fnIdx
            //           << " replaced with ClosureId=" << closureRef.id
            //           << " raw=" << std::hex << constant.rawBits() <<
            //           std::dec
            //           << "\n";
          }
        } else {
          if (func->name == "skipWhitespace" && ci == 0) {
            // std::cerr << "[DBG-HVC] fn[" << i << "]=" << func->name
            //           << " const[" << ci << "] NOT FunctionObjId, tag=" <<
            //           std::hex << constant.rawBits() << std::dec
            //           << " isInt=" << constant.isInt() << " isStrVal=" <<
            //           constant.isStringValId();
            // if (constant.isInt()) std::cerr << " intVal=" <<
            // constant.asInt(); std::cerr << "\n";
          }
        }
      }
      // Also handle default values
      for (auto &dv : func->default_values) {
        if (dv.has_value() && dv->isFunctionObjId()) {
          uint32_t fnIdx = dv->asFunctionObjId();
          auto closureRef =
              heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = dv->asFunctionObjId(),
                                                           .chunk_index = 0,
                                                           .chunk = chunk.get(),
                                                           .chunk_ref = chunk,
                                                           .module_globals = nullptr,
                                                           .upvalues = {}});
          *dv = Value::makeClosureId(closureRef.id);
        }
      }
    }
    current_script_dir_ =
        std::filesystem::path(!resolved->sourcePath.empty() ? resolved->sourcePath
                                                            : resolved->canonicalPath)
            .parent_path()
            .string();

    // Try to load globals from .hvc cache
    std::unordered_map<std::string, Value> cachedGlobals;
    std::vector<ClosureImportRef> closureRefs;
    std::filesystem::path hvcPath = resolved->canonicalPath;
    hvcPath.replace_extension(".hvc");
    // Warm restore skips re-running __main__ on cache hits: strings deserialize
    // as fresh heap strings and imported closures are re-bound via
    // ClosureImportRefs, so no chunk-relative state crosses the round-trip.
    // The restore loop only checks the session cache (never calls loadModule())
    // to avoid circular deps between modules with mutual imports. Older .hvc
    // files without a GLBS trailer return false here and fall back to running
    // Warm restore disabled: closure re-binding across .hvc files creates
    // stale function values on warm load ("non-callable value of type unknown").
    // The bytecode chunk cache remains active; only warm global state restore is dropped.
    bool hasCachedGlobals = false;

    if (hasCachedGlobals && !cachedGlobals.empty()) {
      // Restore globals from cache - this avoids running __main__
      // Populate with host globals first
      for (const auto &[name, value] : host_function_globals_) {
        globals[name] = value;
      }
      // Also carry over namespace objects from caller's globals
      if (!globals_stack_.empty()) {
        auto &callerGlobals = globals_stack_.back().first;
        for (const auto &[name, value] : callerGlobals) {
          if (name.empty() || name[0] == '_')
            continue;
          if (globals.count(name))
            continue;
          if (value.isObjectId()) {
            globals[name] = value;
          }
        }
      }
      // Restore cached globals (lazy tables, etc.)
      for (const auto &[name, value] : cachedGlobals) {
        // Never clobber per-process runtime globals (fs, app, etc.) with the
        // serialized copy — host-fn fields came back as null and app carries
        // stale args. A stale GLBS section from an older binary can still
        // contain them, so guard both serialize and restore.
        if (runtimeGlobalsSkipList().count(name))
          continue;
        globals[name] = value;
      }
      // Create _G mirror
      auto g_obj = createHostObject();
      globals_mirror_object_id_ = g_obj.id;
      globals["_G"] = Value::makeObjectId(g_obj.id);
      for (const auto &[name, value] : host_function_globals_) {
        setHostObjectField(g_obj, name, value);
      }

      // Populate module globals with top-level functions from chunk
      for (const auto &[func_name, func_index] : chunk->getFunctionIndices()) {
        if (globals.find(func_name) == globals.end()) {
          auto closureRef =
              heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = func_index,
                                                           .chunk_index = 0,
                                                           .chunk = chunk.get(),
                                                           .chunk_ref = chunk,
                                                           .module_globals = nullptr,
                                                           .upvalues = {}});
          globals[func_name] = Value::makeClosureId(closureRef.id);
        }
      }

      // Re-bind imported closures from serialized refs
      // Warm loads skip __main__ so imports never re-run; these refs
      // were saved from the cold run's globals and must be restored now.
      for (const auto &ref : closureRefs) {
        // Re-bind imported closures by looking up the source module's exports.
        // Only check the in-memory session cache — never call loadModule() from
        // here. Cold loads handle circular imports progressively via __main__
        // execution; the warm restore path runs inside loadModule() itself, so
        // calling loadModule() for another module that transitively imports back
        // hits the circular-dependency check and throws.
        Value srcExports;
        if (moduleLoader_.isCached(ref.modulePath)) {
          moduleLoader_.getCached(ref.modulePath, &srcExports);
        }
        if (!srcExports.isObjectId()) {
          ::havel::debug("[Cache] deferred closure import '{}' from '{}' (source not yet loaded)",
                         ref.functionName, ref.modulePath);
          continue;
        }
        if (!srcExports.isObjectId()) {
          continue;
        }
        auto *srcObj = heap_.object(srcExports.asObjectId());
        if (!srcObj) {
          continue;
        }
        auto srcClosurePtr = srcObj->get(ref.functionName);
        if (!srcClosurePtr || !srcClosurePtr->isClosureId()) {
          continue;
        }
        Value srcClosure = *srcClosurePtr;
        globals[ref.globalName] = srcClosure;
      }

      // Create module globals snapshot for closures
      auto moduleGlobalsForCache =
          std::make_shared<std::unordered_map<std::string, Value>>(globals);
      for (auto &[name, value] : globals) {
        if (value.isClosureId()) {
          auto *closure = heap_.closure(value.asClosureId());
          if (closure && closure->chunk == chunk.get()) {
            closure->module_globals = moduleGlobalsForCache;
          }
        }
      }
      // Patch closure constants in chunk
      for (size_t fi = 0; fi < chunk->getFunctionCount(); ++fi) {
        const BytecodeFunction *fn = chunk->getFunction(fi);
        if (!fn)
          continue;
        for (const auto &c : fn->constants) {
          if (c.isClosureId()) {
            auto *closure = heap_.closure(c.asClosureId());
            if (closure && !closure->module_globals) {
              closure->module_globals = moduleGlobalsForCache;
            }
          }
        }
        for (const auto &dv : fn->default_values) {
          if (dv.has_value() && dv->isClosureId()) {
            auto *closure = heap_.closure(dv->asClosureId());
            if (closure && !closure->module_globals) {
              closure->module_globals = moduleGlobalsForCache;
            }
          }
        }
      }

      // Keep module chunk alive
      module_chunks_[canonicalKey] = chunk;

      // Build exports object from globals
      ObjectRef exportsRef = createHostObject();
      auto *obj = heap_.object(exportsRef.id);
      uint64_t exportsRootId = pinExternalRoot(Value::makeObjectId(exportsRef.id), "exports");
      for (const auto &[name, value] : globals) {
        if (name.empty() || name[0] == '_')
          continue;
        (*obj)[name] = value;
      }
      unpinExternalRoot(exportsRootId);
      Value exports = Value::makeObjectId(exportsRef.id);

      // Cache and return
      // Merge dotted host functions of the same module name into the exports
      // before caching/publishing (see the cold-path publish below for
      // rationale: a Havel module shadowing a host namespace must keep its
      // host fns).
      {
        const std::string mergePrefix = path + ".";
        const std::string mergeUsPrefix = path + "_";
        if (obj) {
          for (const auto &[fnName, fnVal] : host_function_globals_) {
            std::string localName;
            if (fnName.rfind(mergePrefix, 0) == 0) {
              localName = fnName.substr(mergePrefix.size());
            } else if (fnName.rfind(mergeUsPrefix, 0) == 0) {
              localName = fnName.substr(mergeUsPrefix.size());
            }
            if (!localName.empty() && !obj->get(localName)) {
              obj->set(localName, fnVal);
            }
          }
        }
      }
      moduleLoader_.putCacheWithGlobals(path, exports, moduleGlobalsForCache, cacheSrcPath,
                                        cacheBcPath);
      moduleLoader_.putCacheWithGlobals(canonicalKey, exports, moduleGlobalsForCache, cacheSrcPath,
                                        cacheBcPath);
      pinModuleCacheExports(path, exports);
      pinModuleCacheExports(canonicalKey, exports);
      globals[path] = exports;
      moduleLoadDone(canonicalKey);
      return exports;
    }
    // hasCachedGlobals was false but chunk is loaded from .hvc.
    // Fall through to execute __main__ from the loaded chunk.
    // The execution block below handles both source-compiled and
    // BytecodeCache-loaded chunks uniformly.
  } // close if (BytecodeCache)

load_from_source:
  if (resolved->type != ModuleLoader::ResolvedModule::BytecodeCache) {
    // Read source file and compile
    std::ifstream file(resolved->canonicalPath);
    // Name the actual file in every failure below. The module spec alone
    // ("Module start ...") leaves the reported line unattributable, and a
    // reader checking line 4 of the *importing* script rather than the module
    // is exactly the wrong-file report this addresses.
    const std::string _mod_file =
        !resolved->sourcePath.empty() ? resolved->sourcePath : resolved->canonicalPath;
    if (!file.is_open()) {
      moduleLoadDone(canonicalKey);
      COMPILER_THROW("Failed to open module file: " + resolved->canonicalPath);
    }
    std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    // Set script directory for relative imports within the module
    current_script_dir_ =
        std::filesystem::path(!resolved->sourcePath.empty() ? resolved->sourcePath
                                                            : resolved->canonicalPath)
            .parent_path()
            .string();

    // Compile through the module compiler hook: the SDK registers the
    // parse + ByteCompiler pipeline, runtime-only builds degrade with a
    // clean error instead of linking the compiler.
    auto compiled = ModuleCompilerHook::instance().compileSource(source);
    switch (compiled.status) {
    case SourceCompileStatus::Ok:
      chunk = std::move(compiled.chunk);
      break;
    case SourceCompileStatus::LexError:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file + ") lexer error: " + compiled.error);
    case SourceCompileStatus::ParseError:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file + ") parse error: " + compiled.error);
    case SourceCompileStatus::ParseFailed:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file + ") failed to parse: " + compiled.error);
    case SourceCompileStatus::CompileError:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file +
                     ") compilation error: " + compiled.error);
    case SourceCompileStatus::NullChunk:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file + ") compiler returned null chunk");
    case SourceCompileStatus::NoCompiler:
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " cannot be compiled: " + compiled.error);
    }
    if (!chunk) {
      // Defensive: hook reported Ok without a chunk.
      moduleLoadDone(canonicalKey);
      current_script_dir_ = prev_script_dir;
      COMPILER_THROW("Module " + path + " (" + _mod_file + ") compiler returned null chunk");
    }

    // Auto-cache compiled chunk to ~/.cache/havel. Module compiles run the
    // ByteCompiler directly (strict_mode_ defaults false, no optimizer in
    // this path), so the entry is stamped with that exact configuration.
    //
    // The source text is passed explicitly so the entry's embedded identity
    // (size + sha256) describes the text that was actually COMPILED. Without
    // it, serializeChunk re-reads the file from disk to compute the identity,
    // and the two reads are independent: an edit landing between the compile
    // read and the identity read stamps an entry whose identity matches
    // neither the compiled text nor the file as it was read, and
    // deserializeChunk then rejects it forever - the entry can never be
    // served, so the cache silently stops working for that module.
    autoCacheBytecodeChunk(resolved->canonicalPath, *chunk, false, false, source);
  }

  // Execute the module in a sandboxed globals context
  // Save current globals state
  // Capture the module base layer ONCE, from the engine-main globals
  // (identity null — a module context would only contain that module's
  // own names, post-de-seeding). The base holds the object-typed
  // namespace entries (fs, sys, math, ...) that module code reads via
  // LOAD_GLOBAL's fallback chain; host functions are already covered by
  // the host_function_globals_ step of that chain.
  if (!baseModuleGlobals_ && !globals_identity_) {
    auto base = std::make_shared<std::unordered_map<std::string, Value>>();
    for (const auto &[name, value] : globals) {
      if (name.empty() || name[0] == '_')
        continue;
      if (host_function_globals_.find(name) != host_function_globals_.end())
        continue;
      if (value.isObjectId())
        (*base)[name] = value;
    }
    baseModuleGlobals_ = std::move(base);
  }
  pushGlobalsCopy();
  // The sandbox holds a fresh map, not a module_globals copy — make sure a
  // nested call with a stale-matching identity can't skip its swap.
  globals_identity_.reset();

  // Save caller's immutable_globals_ and create fresh set for sandbox
  auto sandbox_saved_immutable_globals = std::move(immutable_globals_);
  immutable_globals_.clear();

  // Save caller's execution state (stack, locals, frames, chunk, exception)
  auto saved_stack = stack;
  auto saved_locals = locals;
  auto saved_frame_count = frame_count_;
  auto saved_frames = frame_arena_;
  const BytecodeChunk *saved_chunk = current_chunk;
  bool saved_exception = has_current_exception_;
  Value saved_exception_val = current_exception_;

  // Fresh globals for the module — module-own names only.
  //
  // The old implementation seeded every module map with the full
  // host_function_globals_ table (~1200 names) plus the caller's
  // namespace objects, bloating each sidecar to ~1600-2000 entries.
  // Every identity-mismatched cross-module call then copied the whole
  // map into the ambient (`globals = *closure_globals` in doCall and the
  // module-wrapper install), costing ~100-400us per call — ~80% of the
  // self-hosted parser's CPU (see scripts/benchmarks/README.md and
  // module_globals_bench.hv). Reads need no seeding: LOAD_GLOBAL (and
  // resolveGlobalPublic for JIT code) fall back to
  // host_function_globals_ and then baseModuleGlobals_ (the fs/sys/math
  // objects captured above). The _G mirror below still carries the host
  // functions for direct field reads on the mirror object.
  globals.clear();
  auto g_obj = createHostObject();
  globals_mirror_object_id_ = g_obj.id;
  globals["_G"] = Value::makeObjectId(g_obj.id);
  // Also register the _G mirror with host function entries
  for (const auto &[name, value] : host_function_globals_) {
    setHostObjectField(g_obj, name, value);
  }

  // Create a persistent snapshot of the module's globals BEFORE running the
  // module. This snapshot will be used for:
  // 1. Populating globals with top-level function closures (module_globals)
  // 2. Wrapping exports after module execution
  // 3. Restoring for cached module loads
  // NOTE: We create a second snapshot AFTER __main__ for exports/caching,
  // since module-level variables like 'flags = DebugFlags()' are set during
  // __main__.

  // Populate module globals with top-level functions BEFORE running the module,
  // so that functions can call sibling top-level functions during module
  // initialization. Use nullptr for module_globals so these closures use
  // current globals (not the snapshot), allowing them to see variables set
  // during __main__ (e.g., 'flags = DebugFlags()').
  for (const auto &[func_name, func_index] : chunk->getFunctionIndices()) {
    if (globals.find(func_name) == globals.end()) {
      const auto *func = chunk->getFunction(func_index);
      // Build upvalues for the closure from the function's upvalue descriptors
      std::vector<std::shared_ptr<GCHeap::UpvalueCell>> closureUpvalues;
      if (func && !func->upvalues.empty()) {
        closureUpvalues.reserve(func->upvalues.size());
        for (const auto &desc : func->upvalues) {
          if (desc.captures_local) {
            uint32_t abs = toAbsoluteLocal(desc.index);
            ensureLocalIndex(abs);
            auto open_it = open_upvalues.find(abs);
            if (open_it == open_upvalues.end()) {
              auto cell = std::make_shared<GCHeap::UpvalueCell>();
              cell->is_open = true;
              cell->open_index = desc.index;
              cell->locals_base = 0; // module-level, frame locals_base is 0
              open_upvalues.emplace(abs, cell);
              closureUpvalues.push_back(std::move(cell));
            } else {
              closureUpvalues.push_back(open_it->second);
            }
          } else {
            // Upvalue from parent closure - module top-level functions don't have parent closures
            // This should not happen for module top-level functions, but handle gracefully
            closureUpvalues.push_back(nullptr);
          }
        }
      }
      auto closureRef =
          heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = func_index,
                                                       .chunk_index = 0,
                                                       .chunk = chunk.get(),
                                                       .chunk_ref = chunk,
                                                       .module_globals = nullptr,
                                                       .upvalues = std::move(closureUpvalues)});
      globals[func_name] = Value::makeClosureId(closureRef.id);
      // std::cerr << "[MODULE-LOAD]   " << func_name << " -> index " <<
      // func_index
      //           << " added as closure " << closureRef.id << "\n";
    }
  }

  // Set up the module's execution context WITHOUT resetting the heap.
  // execute() would call heap_.reset() which destroys the caller's objects.
  // Instead, we set up the call frame directly (like executePersistent).
  current_chunk = chunk.get();

  // Try to find the module entry point. Self-hosted modules use
  // __init_<safeName> where safeName is derived from the canonical path
  // (replacing /, ., - with _). C++ modules use __main__.
  const auto *entry = chunk->getFunction("__main__");
  if (!entry) {
    // Derive expected self-hosted init function name from canonicalKey
    // (same logic as loader.hv: replace / . - with _)
    std::string safeName = canonicalKey;
    for (char &c : safeName) {
      if (c == '/' || c == '.' || c == '-')
        c = '_';
    }
    std::string initName = "__init_" + safeName;
    entry = chunk->getFunction(initName);
  }
  if (!entry) {
    // Restore everything on error
    popGlobals();
    globals["_G"] = old_g;
    globals_mirror_object_id_ = old_mirror_id;
    stack = std::move(saved_stack);
    locals = std::move(saved_locals);
    immutable_locals_.clear();
    immutable_globals_ = std::move(saved_immutable_globals);
    frame_count_ = saved_frame_count;
    frame_arena_ = std::move(saved_frames);
    current_chunk = saved_chunk;
    has_current_exception_ = saved_exception;
    current_exception_ = saved_exception_val;
    current_script_dir_ = prev_script_dir;
    moduleLoadDone(canonicalKey);
    COMPILER_THROW("Module " + path + " has no __main__ or __init_* entry point");
  }

  while (!stack.empty())
    stack.pop_back();
  locals.clear();
  frame_count_ = 0;
  open_upvalues.clear();
  immutable_locals_.clear();
  has_current_exception_ = false;
  current_exception_ = nullptr;

  if (frame_arena_.size() <= frame_count_) {
    frame_arena_.push_back(CallFrame{entry, chunk.get(), 0, 0, 0, false, {}, {}, 0, {}});
  } else {
    frame_arena_[frame_count_] = CallFrame{entry, chunk.get(), 0, 0, 0, false, {}, {}, 0, {}};
  }
  frame_count_++;
  locals.resize(entry->local_count);

  // Execute the module's bytecode (same heap, sandboxed globals)
  Value exec_result;
  try {
    runDispatchLoop(0);
    if (!stack.empty()) {
      exec_result = stack.back();
      stack.pop_back();
    }
  } catch (...) {
    // Restore caller's globals and execution state on error
    popGlobals();
    globals["_G"] = old_g;
    globals_mirror_object_id_ = old_mirror_id;
    stack = std::move(saved_stack);
    locals = std::move(saved_locals);
    immutable_locals_.clear();
    immutable_globals_ = std::move(saved_immutable_globals);
    frame_count_ = saved_frame_count;
    frame_arena_ = std::move(saved_frames);
    current_chunk = saved_chunk;
    has_current_exception_ = saved_exception;
    current_exception_ = saved_exception_val;
    current_script_dir_ = prev_script_dir;
    moduleLoadDone(canonicalKey);
    throw;
  }

  // Keep module chunk alive so exported functions can reference it
  module_chunks_[canonicalKey] = chunk;

  // Create a FINAL snapshot of module globals AFTER __main__ runs.
  // This includes runtime variables like 'flags = DebugFlags()'.
  // Use this for wrapping exports and for cached module loads.
  auto moduleGlobalsForCache = std::make_shared<std::unordered_map<std::string, Value>>(globals);
  // Register as this chunk's authoritative module map: closures created
  // with a stale/null module_globals (module-load-time CLOSURE creations
  // and their aliases captured into snapshot copies) resolve through
  // moduleGlobalsForChunk so lazily-built module state has one home.
  module_globals_by_chunk_[chunk.get()] = moduleGlobalsForCache;

  // Update all closures in the module's globals to use this snapshot as their
  // module_globals. This allows them to access module-level variables (like
  // 'errors = []') when called later.
  for (auto &[name, value] : globals) {
    if (value.isClosureId()) {
      auto *closure = heap_.closure(value.asClosureId());
      if (closure && closure->chunk == chunk.get()) {
        closure->module_globals = moduleGlobalsForCache;
      }
    }
  }

  // Also patch closure constants embedded in the chunk's function constant
  // pools. Nested functions (no upvalues) are emitted as LOAD_CONST fn[i] and
  // get wrapped into Closures at .hvc deserialization time (see
  // VM.cpp:3896-3942). Those closures start with module_globals=nullptr so
  // STORE_GLOBAL writeback (VMDispatch.cpp:174-178) is skipped — module state
  // changes inside them (e.g. pratt::pos++ inside advance()) never persist.
  // Assign the shared moduleGlobalsForCache snapshot so they write back to the
  // same map the top-level Parser() closure reads.
  for (size_t fi = 0; fi < chunk->getFunctionCount(); ++fi) {
    const BytecodeFunction *fn = chunk->getFunction(fi);
    if (!fn)
      continue;
    for (const auto &c : fn->constants) {
      if (c.isClosureId()) {
        auto *closure = heap_.closure(c.asClosureId());
        if (closure && !closure->module_globals) {
          closure->module_globals = moduleGlobalsForCache;
        }
      }
    }
    for (const auto &dv : fn->default_values) {
      if (dv.has_value() && dv->isClosureId()) {
        auto *closure = heap_.closure(dv->asClosureId());
        if (closure && !closure->module_globals) {
          closure->module_globals = moduleGlobalsForCache;
        }
      }
    }
  }

  // Materialize chunk-relative values into heap-stable values before
  // restoring the caller's chunk. StringValId and FunctionObjId are
  // indices into the *module's* chunk — they'd resolve against the
  // caller's chunk after restore, producing garbage.
  //
  // If this Havel module shadows a host (lazy) module, use the host
  // module's object as the exports base so that config { ... } blocks
  // (which set properties on the host module object via aliases like
  // 'conf') and 'use "std/config" as cfg' refer to the SAME object.
  // E.g. std/config shadows the 'config' lazy module; its object has
  // properties set by 'config { Debug.ForceMinimal = 0 }' and should
  // also have the wrapper functions (get, set, save, load, ...) from
  // the Havel module merged in.
  bool shadowingHostModule = false;
  Value hostModuleObj;
  {
    std::string pathBasename = path;
    size_t slashPos = pathBasename.find_last_of('/');
    if (slashPos != std::string::npos)
      pathBasename = pathBasename.substr(slashPos + 1);
    for (const auto &[lmName, lmDesc] : lazy_modules_) {
      if (!lmDesc.loaded)
        continue;
      bool nameMatch = (lmName == pathBasename);
      for (const auto &alias : lmDesc.aliases) {
        if (alias == pathBasename) {
          nameMatch = true;
          break;
        }
      }
      if (!nameMatch)
        continue;
      auto git = globals.find(lmName);
      if (git != globals.end() && git->second.isObjectId()) {
        auto *lmobj = heap_.object(git->second.asObjectId());
        if (lmobj && !lmobj->get("__lazy__")) {
          hostModuleObj = git->second;
          shadowingHostModule = true;
          break;
        }
      }
    }
    // Plain host-fn namespace object (buildNamespaceGlobals) with the same
    // name as the module being loaded: merge the module's exports INTO it
    // instead of producing a fresh object nobody else can see.
    if (!shadowingHostModule) {
      Value shadowNamespace;
      if (findGlobalValueByName(pathBasename, &shadowNamespace) &&
          isHostFnNamespaceObject(shadowNamespace)) {
        hostModuleObj = shadowNamespace;
        shadowingHostModule = true;
      }
    }
  }

  // Collect names of host functions that already exist on the host module
  // object, so we don't add Havel wrappers with the same name (which would
  // cause infinite recursion: wrapper 'get' calls 'config.get', but config
  // and the exports are the same object, so 'config.get' finds the wrapper
  // again).
  std::unordered_set<std::string> hostModuleFuncNames;
  if (shadowingHostModule && hostModuleObj.isObjectId()) {
    auto *hmObj = heap_.object(hostModuleObj.asObjectId());
    if (hmObj) {
      for (const auto &[k, v] : *hmObj) {
        if (v.isHostFuncId())
          hostModuleFuncNames.insert(k);
      }
    }
  }

  ObjectRef exportsRef;
  if (shadowingHostModule && hostModuleObj.isObjectId()) {
    exportsRef = ObjectRef{hostModuleObj.asObjectId(), true};
  } else {
    exportsRef = createHostObject();
  }
  auto *obj = heap_.object(exportsRef.id);
  int exportCount = 0;
  (void)exportCount;
  uint64_t exportsRootId = pinExternalRoot(Value::makeObjectId(exportsRef.id), "exports");
  for (const auto &[name, value] : globals) {
    if (name.empty() || name[0] == '_')
      continue;
    // When shadowing a host module, skip Havel functions that have the same
    // name as an existing host function on the host module object — the
    // host function is already available and adding a wrapper that calls
    // config.<name>() would cause infinite recursion (config == exports).
    // Values can be ClosureId (cached .hvc loads) or FunctionObjId (fresh
    // source compile) — match by NAME, not value flavor.
    if (shadowingHostModule && hostModuleFuncNames.count(name))
      continue;
    // (No inherited-globals filter: module globals are no longer seeded
    // with the stdlib, so the map only ever holds module-own names — a
    // module redefining a host name is a real module export.)
    Value materialized = deepMaterializeStrings(value, current_chunk);
    materialized =
        deepWrapModuleFunctions(materialized, chunk, moduleGlobalsForCache, canonicalKey, name);
    (*obj)[name] = materialized;
    exportCount++;
  }
  unpinExternalRoot(exportsRootId);
  Value exports = Value::makeObjectId(exportsRef.id);

  // Merge C++ host module globals (e.g., math.ceil, math.sqrt) into exports
  // when a .hv module shadows a native module. The .hv module's own exports
  // take priority; host functions are only added for missing keys.
  {
    // Also check host module name + aliases as prefixes, not just path.
    std::vector<std::string> prefixes;
    prefixes.push_back(path + ".");
    std::string pathBasename = path;
    size_t slashPos = pathBasename.find_last_of('/');
    if (slashPos != std::string::npos)
      pathBasename = pathBasename.substr(slashPos + 1);
    for (const auto &[lmName, lmDesc] : lazy_modules_) {
      if (lmName == pathBasename) {
        prefixes.push_back(lmName + ".");
        for (const auto &alias : lmDesc.aliases)
          prefixes.push_back(alias + ".");
      }
    }
    for (const auto &[name, value] : host_function_globals_) {
      bool matched = false;
      std::string localName;
      for (const auto &prefix : prefixes) {
        if (name.rfind(prefix, 0) == 0) {
          localName = name.substr(prefix.size());
          matched = true;
          break;
        }
      }
      if (!matched)
        continue;
      if (!obj->get(localName)) {
        (*obj)[localName] = value;
      }
    }
  }

  // Make the module namespace callable when it exports a function named
  // after the module itself (e.g. module print exporting fn print).
  // `use "print"` binds the namespace over the builtin print host fn;
  // without a __call on the namespace object, plain print("x") then dies
  // with "Attempted to call non-callable value of type object" (see
  // scripts/tests/main/test_print.hv). CALL on objects already honors
  // __call / op_call (VMControlFlow.cpp), so wiring the same-named export
  // as __call restores both spellings: print.fmt(...) and print(...).
  {
    std::string selfName = path;
    size_t slashPos = selfName.find_last_of('/');
    if (slashPos != std::string::npos)
      selfName = selfName.substr(slashPos + 1);
    auto *selfExport = obj->get(selfName);
    if (selfExport && (selfExport->isHostFuncId() || selfExport->isFunctionObjId() ||
                       selfExport->isClosureId())) {
      if (!obj->get("__call")) {
        (*obj)["__call"] = *selfExport;
      }
    }
  }

  // Restore caller's globals and execution state
  // But first, capture any lazy module objects that were initialized
  // during the module's execution (e.g., fs, sys) so we can propagate
  // them to the caller's globals — otherwise the caller still has
  // the stale lazy proxy objects.
  std::unordered_map<std::string, Value> lazyModuleUpdates;
  for (const auto &lm : lazy_modules_) {
    if (lm.second.loaded) {
      auto git = globals.find(lm.first);
      if (git != globals.end() && git->second.isObjectId()) {
        auto *lmobj = heap_.object(git->second.asObjectId());
        if (lmobj && !lmobj->get("__lazy__")) {
          lazyModuleUpdates[lm.first] = git->second;
          for (const auto &alias : lm.second.aliases) {
            auto aliasIt = globals.find(alias);
            if (aliasIt != globals.end() && aliasIt->second.isObjectId()) {
              auto *aliasObj = heap_.object(aliasIt->second.asObjectId());
              if (aliasObj && !aliasObj->get("__lazy__")) {
                lazyModuleUpdates[alias] = aliasIt->second;
              }
            }
          }
        }
      }
    }
  }
  if (!globals_stack_.empty()) {
    popGlobals();
  }
  // Restore caller's immutable_globals_ (sandbox had its own cleared set)
  immutable_globals_ = std::move(sandbox_saved_immutable_globals);
  // Propagate lazy module objects to the caller's globals
  for (const auto &[name, value] : lazyModuleUpdates) {
    globals[name] = value;
  }
  globals["_G"] = old_g;
  globals_mirror_object_id_ = old_mirror_id;
  stack = std::move(saved_stack);
  locals = std::move(saved_locals);
  immutable_locals_.clear();
  frame_count_ = saved_frame_count;
  frame_arena_ = std::move(saved_frames);
  current_chunk = saved_chunk;
  has_current_exception_ = saved_exception;
  current_exception_ = saved_exception_val;
  current_script_dir_ = prev_script_dir;

  // Cache under both keys via canonical ModuleLoader.
  // Use the module's globals (captured before restoring caller's globals)
  // so runtime variables like 'flags = DebugFlags()' are included in the
  // snapshot for cached loads. Pass the source / bytecode paths so the
  // loader can self-invalidate when either changes on disk.
  moduleLoader_.putCacheWithGlobals(path, exports, moduleGlobalsForCache, cacheSrcPath,
                                    cacheBcPath);
  moduleLoader_.putCacheWithGlobals(canonicalKey, exports, moduleGlobalsForCache, cacheSrcPath,
                                    cacheBcPath);
  pinModuleCacheExports(path, exports);
  pinModuleCacheExports(canonicalKey, exports);

  // Update persistent hash index for this module
  if (!cacheSrcPath.empty() || !cacheBcPath.empty()) {
    // Key the persistent hash index by the name the loader uses at lookup
    // time. For flat-cache loads the .hvc basename IS the cache name
    // (lang.<stem> / std.<stem> / <stem>.<path-hash>). For source or
    // side-by-side loads, derive it from the canonical source path so
    // same-stem files cannot collide (the loader only ever validates flat
    // cache entries by this key).
    std::string moduleName;
    bool inFlatCache = false;
    if (!cacheBcPath.empty()) {
      std::string cacheDir = moduleLoader_.getCacheDir();
      inFlatCache = cacheBcPath.rfind(cacheDir, 0) == 0;
    }
    if (inFlatCache) {
      moduleName = std::filesystem::path(cacheBcPath).stem().string();
    } else {
      // Same key derivation as the loader's flat-cache lookup, so the
      // index entry this writes is under the key the loader reads.
      moduleName = moduleLoader_.cacheFileNameForContent(cacheSrcPath);
    }
    std::string hash = moduleLoader_.sha256FileHex(cacheSrcPath);
    if (!hash.empty()) {
      moduleLoader_.updateHashIndex(moduleName, hash);
    }
  }

  // The GLBS globals-append write used to live here. Removed (db9ee982):
  // the warm restore path is disabled (hasCachedGlobals pinned false above
  // after stale closure re-binding produced "non-callable value" failures),
  // so nothing ever read these sections. Worse, on files whose header
  // chunkDataEnd cannot parse (globals-only blobs, no HVC magic), the
  // rewrite treated the whole file as chunk data and stacked one more
  // [globals][GLBS] section per cold load: modules/lang/math/math.hvc grew
  // to 221MB, and every launch re-serialized + rewrote that whole file
  // under an exclusive flock, serializing all concurrent havel processes
  // behind a ~30s lock queue. This re-add was a working-tree regression
  // on top of the merged deletion; do not reintroduce it.

  // Also store in globals so GC scans it as a root
  // (the module cache is not a GC root, so cached objects can be collected)
  globals[path] = exports;
  moduleLoadDone(canonicalKey);

  return exports;
}

// ============================================================================
// Globals serialization for .hvc cache
// ============================================================================

std::vector<uint8_t> VM::serializeGlobals(const std::unordered_map<std::string, Value> &globals,
                                          const std::string &thisModuleKey) {
  std::vector<uint8_t> data;
  auto append = [&data](const void *ptr, size_t size) {
    if (ptr == nullptr || size == 0)
      return;
    data.insert(data.end(), static_cast<const uint8_t *>(ptr),
                static_cast<const uint8_t *>(ptr) + size);
  };

  // String table for deduplication
  std::unordered_map<std::string, uint32_t> stringTable;
  std::vector<std::string> stringList;
  auto getStringId = [&](const std::string &str) -> uint32_t {
    auto it = stringTable.find(str);
    if (it != stringTable.end())
      return it->second;
    uint32_t id = static_cast<uint32_t>(stringList.size());
    stringTable[str] = id;
    stringList.push_back(str);
    return id;
  };

  // Filter and count globals to serialize (skip private/internal).
  // and runtime-built environment objects (app/system/scheduler/...):
  // they are reconstructed per the process by VMHostFunctions and would
  // otherwise bake a stale args array (e.g. build-time script paths) into
  // the .hvc, or restore host-module objects whose host-fn fields serialized
  // to null (breaking fs reads).
  static const std::unordered_set<std::string> &runtimeGlobals = runtimeGlobalsSkipList();
  std::vector<std::pair<std::string, Value>> toSerialize;
  // Imported closures (defined in a different module) are not recreated from
  // this module's own chunk on warm load, so serialize them as refs.
  std::vector<std::pair<std::string, ClosureImportRef>> closureImports;
  std::shared_ptr<BytecodeChunk> ownChunk;
  if (!thisModuleKey.empty()) {
    auto ownIt = module_chunks_.find(thisModuleKey);
    if (ownIt != module_chunks_.end())
      ownChunk = ownIt->second;
  }
  toSerialize.reserve(globals.size());
  for (const auto &[name, value] : globals) {
    if (name.empty() || name[0] == '_')
      continue;
    if (runtimeGlobals.count(name))
      continue;
    // Skip host functions (they're re-registered on load)
    if (value.isHostFuncId()) {
      // Serialize $module_closure_ and $module_fn_ entries (and
      // plain-name imports resolving to such wrappers) as closure refs
      // so warm loads can re-register them. The plain-name case arises
      // when `use { fn } from "m"` binds the wrapper host-fn directly
      // under the field name: host_function_names_[hostIdx] still
      // carries the underlying $module_*<key>_<field> registration.
      static const std::string kModuleClosurePrefix = "$module_closure_";
      static const std::string kModuleFnPrefix = "$module_fn_";
      std::string regName;
      uint32_t hostIdx = value.asHostFuncId();
      if (hostIdx < host_function_names_.size()) {
        regName = host_function_names_[hostIdx];
      }
      const std::string &probe = regName.empty() ? name : regName;
      // The wrapper name is an ambiguous concatenation (keys/fields may
      // contain '_'), so never re-parse it: use the metadata recorded at
      // registration time. Wrappers without metadata are skipped.
      auto metaIt = host_module_wrapper_meta_.find(probe);
      if (metaIt == host_module_wrapper_meta_.end()) {
        continue;
      }
      const auto &srcKey = metaIt->second.first;
      const auto &fieldName = metaIt->second.second;
      if (!srcKey.empty() && !fieldName.empty()) {
        closureImports.emplace_back(name, ClosureImportRef{srcKey, fieldName, name});
      }
      continue;
    }
    if (value.isFunctionObjId()) {
      // top-level function index: recreated from this chunk's function
      // table on warm load (the fn-indices loop), no need to serialize.
      continue;
    }
    if (value.isClosureId()) {
      auto *closure = heap_.closure(value.asClosureId());
      if (!closure || !closure->chunk)
        continue;
      // Local closures are recreated from this module's chunk on load.
      if (ownChunk && closure->chunk == ownChunk.get())
        continue; // Foreign closure (imported from another module): emit a ref so
      // warm loads can re-bind it from the source module's exports.
      const BytecodeFunction *fn = closure->chunk->getFunction(closure->function_index);
      if (!fn)
        continue;
      std::string srcKey;
      for (const auto &[k, c] : module_chunks_) {
        if (c.get() == closure->chunk) {
          srcKey = k;
          break;
        }
      }
      if (srcKey.empty())
        continue;
      closureImports.emplace_back(name, ClosureImportRef{srcKey, fn->name, name});
      continue;
    }
    toSerialize.emplace_back(name, value);
  }

  // Write globals count
  uint32_t numGlobals = static_cast<uint32_t>(toSerialize.size() + closureImports.size());
  append(&numGlobals, sizeof(numGlobals));

  // First pass: collect all strings
  for (const auto &[name, value] : toSerialize) {
    getStringId(name);
    // Collect strings from value
    std::unordered_set<uint32_t> visitedObj;
    std::unordered_set<uint32_t> visitedArr;
    std::function<void(const Value &)> collectStrings = [&](const Value &v) {
      if (v.isStringId()) {
        const std::string *strPtr = heap_.string(v.asStringId());
        if (strPtr)
          getStringId(*strPtr);
      } else if (v.isStringValId()) {
        // StringValId references chunk string table - not in heap
        // We'll handle these separately if needed
      } else if (v.isObjectId()) {
        uint32_t id = v.asObjectId();
        // Guard against object cycles (e.g. a globals mirror that
        // references itself) — without this, a self-referential
        // object overflows the stack in serializeGlobals.
        if (!visitedObj.insert(id).second)
          return;
        auto *obj = heap_.object(id);
        if (obj) {
          for (const auto &kv : *obj) {
            getStringId(kv.first);
            collectStrings(kv.second);
          }
        }
      } else if (v.isArrayId()) {
        uint32_t id = v.asArrayId();
        if (!visitedArr.insert(id).second)
          return;
        auto *obj = heap_.array(id);
        if (obj) {
          for (const auto &val : *obj) {
            collectStrings(val);
          }
        }
      }
    };
    collectStrings(value);
  }
  // Collect strings for closure import refs
  for (const auto &[name, ref] : closureImports) {
    getStringId(name);
    getStringId(ref.modulePath);
    getStringId(ref.functionName);
    getStringId(ref.globalName);
  }

  // Write string table
  uint32_t numStrings = static_cast<uint32_t>(stringList.size());
  append(&numStrings, sizeof(numStrings));
  for (const auto &s : stringList) {
    uint32_t len = static_cast<uint32_t>(s.size());
    append(&len, sizeof(len));
    if (len > 0)
      append(s.data(), len);
  }

  // Type tags
  constexpr uint8_t TAG_NULL = 0;
  constexpr uint8_t TAG_BOOL = 1;
  constexpr uint8_t TAG_INT = 2;
  constexpr uint8_t TAG_DOUBLE = 3;
  constexpr uint8_t TAG_STRING = 4;
  constexpr uint8_t TAG_OBJECT = 5;
  constexpr uint8_t TAG_ARRAY = 6;
  constexpr uint8_t TAG_CLOSURE_REF = 7;

  // Second pass: serialize values
  std::unordered_set<uint32_t> serVisitedObj;
  std::unordered_set<uint32_t> serVisitedArr;
  std::function<void(const Value &)> serializeValue = [&](const Value &v) {
    if (v.isNull()) {
      append(&TAG_NULL, 1);
    } else if (v.isBool()) {
      append(&TAG_BOOL, 1);
      uint8_t b = v.asBool() ? 1 : 0;
      append(&b, 1);
    } else if (v.isInt()) {
      append(&TAG_INT, 1);
      int64_t val = v.asInt();
      append(&val, sizeof(val));
    } else if (v.isDouble()) {
      append(&TAG_DOUBLE, 1);
      double val = v.asDouble();
      append(&val, sizeof(val));
    } else if (v.isStringId()) {
      append(&TAG_STRING, 1);
      const std::string *strPtr = heap_.string(v.asStringId());
      if (strPtr) {
        uint32_t strId = getStringId(*strPtr);
        append(&strId, sizeof(strId));
      } else {
        uint32_t strId = getStringId("");
        append(&strId, sizeof(strId));
      }
    } else if (v.isObjectId()) {
      uint32_t id = v.asObjectId();
      // Cycle guard: a self-referential object would recurse forever
      // here (same crash as collectStrings). Emit null for the cycle.
      if (!serVisitedObj.insert(id).second) {
        append(&TAG_NULL, 1);
        return;
      }
      append(&TAG_OBJECT, 1);
      auto *obj = heap_.object(id);
      if (obj) {
        uint32_t count = static_cast<uint32_t>(obj->size());
        append(&count, sizeof(count));
        for (const auto &[k, val] : *obj) {
          uint32_t keyId = getStringId(k);
          append(&keyId, sizeof(keyId));
          serializeValue(val);
        }
      } else {
        uint32_t count = 0;
        append(&count, sizeof(count));
      }
      serVisitedObj.erase(id);
    } else if (v.isArrayId()) {
      uint32_t id = v.asArrayId();
      if (!serVisitedArr.insert(id).second) {
        append(&TAG_NULL, 1);
        return;
      }
      append(&TAG_ARRAY, 1);
      auto *obj = heap_.array(id);
      if (obj) {
        uint32_t count = static_cast<uint32_t>(obj->size());
        append(&count, sizeof(count));
        for (const auto &val : *obj) {
          serializeValue(val);
        }
      } else {
        uint32_t count = 0;
        append(&count, sizeof(count));
      }
      serVisitedArr.erase(id);
    } else {
      // Unsupported type (closure, host function, etc.) - serialize as null
      append(&TAG_NULL, 1);
    }
  };

  for (const auto &[name, value] : toSerialize) {
    uint32_t nameId = getStringId(name);
    append(&nameId, sizeof(nameId));
    serializeValue(value);
  }
  // Emit closure import refs (imported functions from other modules).
  // Format per entry: [nameId][TAG_CLOSURE_REF][modulePathId][functionNameId][globalNameId]
  for (const auto &[name, ref] : closureImports) {
    uint32_t nameId = getStringId(name);
    append(&nameId, sizeof(nameId));
    append(&TAG_CLOSURE_REF, 1);
    uint32_t modId = getStringId(ref.modulePath);
    append(&modId, sizeof(modId));
    uint32_t fnId = getStringId(ref.functionName);
    append(&fnId, sizeof(fnId));
    uint32_t gnId = getStringId(ref.globalName);
    append(&gnId, sizeof(gnId));
  }

  // Append marker at the END: "GLBS" + 4-byte offset to start of globals section
  // The globals section starts after the chunk data, so we need to know the chunk size
  // But we don't have that here. Instead, we'll write the globals section size at the end.
  // Format: [globals data][GLBS][globals_size]
  uint32_t globalsSize = static_cast<uint32_t>(data.size());
  append("GLBS", 4);
  append(&globalsSize, sizeof(globalsSize));

  return data;
}

std::unordered_map<std::string, Value>
VM::deserializeGlobals(std::span<const uint8_t> data, std::vector<ClosureImportRef> *outRefs) {
  std::unordered_map<std::string, Value> globals;
  size_t pos = 0;

  auto read = [&data, &pos](void *out, size_t size) -> bool {
    if (pos + size > data.size())
      return false;
    std::memcpy(out, data.data() + pos, size);
    pos += size;
    return true;
  };

  // Read globals count
  uint32_t numGlobals = 0;
  if (!read(&numGlobals, sizeof(numGlobals)))
    return globals;

  // Read string table
  uint32_t numStrings = 0;
  if (!read(&numStrings, sizeof(numStrings)))
    return globals;
  std::vector<std::string> stringList;
  stringList.reserve(numStrings);
  for (uint32_t i = 0; i < numStrings; ++i) {
    uint32_t len = 0;
    if (!read(&len, sizeof(len)))
      return globals;
    std::string s(len, '\0');
    if (len > 0) {
      if (pos + len > data.size())
        return globals;
      std::memcpy(s.data(), data.data() + pos, len);
      pos += len;
    }
    stringList.push_back(std::move(s));
  }

  // Type tags
  constexpr uint8_t TAG_NULL = 0;
  constexpr uint8_t TAG_BOOL = 1;
  constexpr uint8_t TAG_INT = 2;
  constexpr uint8_t TAG_DOUBLE = 3;
  constexpr uint8_t TAG_STRING = 4;
  constexpr uint8_t TAG_OBJECT = 5;
  constexpr uint8_t TAG_ARRAY = 6;
  constexpr uint8_t TAG_CLOSURE_REF = 7;

  std::function<std::optional<Value>(std::optional<uint8_t>)> deserializeValue =
      [&](std::optional<uint8_t> preTag) -> std::optional<Value> {
    uint8_t tag = 0;
    if (preTag.has_value()) {
      tag = *preTag;
    } else if (!read(&tag, 1)) {
      return std::nullopt;
    }

    switch (tag) {
    case TAG_NULL:
      return nullptr;
    case TAG_BOOL: {
      uint8_t b = 0;
      if (!read(&b, 1))
        return std::nullopt;
      return Value::makeBool(b != 0);
    }
    case TAG_INT: {
      int64_t val = 0;
      if (!read(&val, sizeof(val)))
        return std::nullopt;
      return val;
    }
    case TAG_DOUBLE: {
      double val = 0;
      if (!read(&val, sizeof(val)))
        return std::nullopt;
      return val;
    }
    case TAG_STRING: {
      uint32_t strId = 0;
      if (!read(&strId, sizeof(strId)))
        return std::nullopt;
      if (strId < stringList.size()) {
        auto strRef = heap_.allocateString(stringList[strId]);
        return Value::makeStringId(strRef.id);
      }
      return nullptr;
    }
    case TAG_OBJECT: {
      uint32_t count = 0;
      if (!read(&count, sizeof(count)))
        return std::nullopt;
      auto objRef = createHostObject();
      auto *obj = heap_.object(objRef.id);
      if (obj) {
        for (uint32_t i = 0; i < count; ++i) {
          uint32_t keyId = 0;
          if (!read(&keyId, sizeof(keyId)))
            return std::nullopt;
          std::string key = (keyId < stringList.size()) ? stringList[keyId] : "";
          auto valOpt = deserializeValue(std::nullopt);
          if (valOpt) {
            (*obj)[key] = *valOpt;
          }
        }
      }
      return Value::makeObjectId(objRef.id);
    }
    case TAG_ARRAY: {
      uint32_t count = 0;
      if (!read(&count, sizeof(count)))
        return std::nullopt;
      // Create array by pushing elements
      // We'll build it as an object with numeric keys for simplicity
      auto objRef = createHostObject();
      auto *obj = heap_.object(objRef.id);
      if (obj) {
        for (uint32_t i = 0; i < count; ++i) {
          auto valOpt = deserializeValue(std::nullopt);
          if (valOpt) {
            (*obj)[std::to_string(i)] = *valOpt;
          }
        }
      }
      // Convert to array
      // For now return as object - the VM can convert if needed
      return Value::makeObjectId(objRef.id);
    }
    default:
      return nullptr;
    }
  };

  for (uint32_t i = 0; i < numGlobals; ++i) {
    uint32_t nameId = 0;
    if (!read(&nameId, sizeof(nameId)))
      break;
    std::string name = (nameId < stringList.size()) ? stringList[nameId] : "";
    // Peek the tag for this global's value
    if (pos >= data.size())
      break;
    uint8_t tag = data[pos];
    if (tag == TAG_CLOSURE_REF && outRefs) {
      // Skip the tag byte
      ++pos;
      // Read modulePath string id
      uint32_t modId = 0;
      if (!read(&modId, sizeof(modId)))
        break;
      std::string modPath = (modId < stringList.size()) ? stringList[modId] : "";
      // Read functionName string id
      uint32_t fnId = 0;
      if (!read(&fnId, sizeof(fnId)))
        break;
      std::string fnName = (fnId < stringList.size()) ? stringList[fnId] : "";
      // Read globalName string id
      uint32_t gnId = 0;
      if (!read(&gnId, sizeof(gnId)))
        break;
      std::string globalName = (gnId < stringList.size()) ? stringList[gnId] : "";
      outRefs->push_back(ClosureImportRef{modPath, fnName, globalName});
      // Do NOT add to globals map; the warm restore path will populate it.
      continue;
    }
    auto valOpt = deserializeValue(std::nullopt);
    if (valOpt) {
      globals[name] = *valOpt;
    }
  }

  return globals;
}

void VM::writeGlobalsToHvc(const std::string &hvcPath, const std::vector<uint8_t> &globalsData) {
  // Rewrite the .hvc as [chunk][globals-section] in one atomic
  // temp-file rename, under an advisory lock. History: the old
  // "ab"-only mode stacked one [globals][GLBS][size] section per cold
  // load (268 nested sections / 26MB dead weight observed), and a
  // truncate-then-append fix still raced when concurrent processes
  // cold-loaded the same module (the test suite runs 4 workers): one
  // process truncated while another was mid-append, leaving a second
  // section plus garbage after it. The section start is found by
  // first-marker arithmetic (chunk_end = firstMarker - size@marker),
  // which also crosses the marker-less partial sections interrupted
  // writes leave behind; then the whole surviving chunk plus this
  // run's section is written via rename so readers never observe a
  // torn file.
  std::error_code ec;
  // Serialize writers on the target file. The lock file is a sibling
  // .lock path so it never aliases the cache file itself.
  const std::string lockPath = hvcPath + ".lock";
  int lockFd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0644);
  if (lockFd >= 0) {
    flock(lockFd, LOCK_EX);
  }

  std::vector<uint8_t> existing;
  bool haveExisting = false;
  if (std::filesystem::exists(hvcPath, ec) && !ec) {
    std::ifstream probe(hvcPath, std::ios::binary | std::ios::ate);
    if (probe) {
      const std::streamsize fileSize = probe.tellg();
      if (fileSize > 0) {
        existing.resize(static_cast<size_t>(fileSize));
        probe.seekg(0, std::ios::beg);
        probe.read(reinterpret_cast<char *>(existing.data()), fileSize);
        haveExisting = probe.good() || probe.eof();
      }
    }
  }

  std::vector<uint8_t> out;
  if (haveExisting) {
    const size_t chunkEnd = ValueSerializer::chunkDataEnd(std::span<const uint8_t>(existing));
    if (chunkEnd > 0 && chunkEnd <= existing.size()) {
      out.assign(existing.begin(), existing.begin() + chunkEnd);
    } else {
      out = std::move(existing);
    }
  }
  out.insert(out.end(), globalsData.begin(), globalsData.end());

  const std::string tmpPath = hvcPath + ".tmp." + std::to_string(static_cast<uint64_t>(::getpid()));
  {
    std::ofstream tmp(tmpPath, std::ios::binary | std::ios::trunc);
    if (tmp) {
      tmp.write(reinterpret_cast<const char *>(out.data()),
                static_cast<std::streamsize>(out.size()));
      tmp.flush();
    }
  }
  std::filesystem::rename(tmpPath, hvcPath, ec);
  if (ec) {
    ::havel::debug("[writeGlobalsToHvc] rename failed for {}: {}", hvcPath, ec.message());
    std::filesystem::remove(tmpPath, ec);
  }
  if (lockFd >= 0) {
    flock(lockFd, LOCK_UN);
    ::close(lockFd);
  }
}

std::optional<std::vector<uint8_t>> VM::readGlobalsFromHvc(const std::string &hvcPath) {
  std::ifstream file(hvcPath, std::ios::binary | std::ios::ate);
  if (!file.is_open()) {
    return std::nullopt;
  }

  std::streamsize size = file.tellg();
  if (size < 8) {
    return std::nullopt;
  }

  // Read last 8 bytes to check for "GLBS" marker + size
  file.seekg(-8, std::ios::end);
  char marker[4];
  uint32_t globalsSize = 0;
  file.read(marker, 4);
  file.read(reinterpret_cast<char *>(&globalsSize), 4);

  if (marker[0] != 'G' || marker[1] != 'L' || marker[2] != 'B' || marker[3] != 'S') {
    return std::nullopt;
  }

  if (globalsSize > static_cast<uint32_t>(size) - 8) {
    return std::nullopt;
  }

  // Read globals data from (end - 8 - globalsSize) to (end - 8)
  std::streampos globalsStart = size - 8 - globalsSize;
  file.seekg(globalsStart);
  std::vector<uint8_t> globalsData(globalsSize);
  file.read(reinterpret_cast<char *>(globalsData.data()), globalsSize);

  return globalsData;
}

bool VM::deserializeGlobalsFromHvc(const std::string &hvcPath,
                                   std::unordered_map<std::string, Value> &outGlobals,
                                   std::vector<ClosureImportRef> *outRefs) {
  auto globalsDataOpt = readGlobalsFromHvc(hvcPath);
  if (!globalsDataOpt)
    return false;

  auto globalsData = *globalsDataOpt;
  // readGlobalsFromHvc already strips the trailing [GLBS][size] trailer
  // and returns only the serialized payload ([numGlobals][string table]
  // [name+value...]...). Feed it directly — skipping bytes here would
  // drop the leading numGlobals field and yield an empty result,
  // forcing the slow recompile+serialize path every launch.
  if (globalsData.empty())
    return false;
  std::span<const uint8_t> data(globalsData.data(), globalsData.size());

  outGlobals = deserializeGlobals(data, outRefs);
  return !outGlobals.empty();
}

Value VM::loadScript(const std::string &path) {
  auto resolved = moduleLoader_.resolve(path, current_script_dir_);
  if (!resolved) {
    std::filesystem::path directPath(path);
    std::error_code ec;
    if (std::filesystem::exists(directPath, ec)) {
      resolved = ModuleLoader::ResolvedModule{ModuleLoader::ResolvedModule::UserSource,
                                              std::filesystem::canonical(directPath, ec).string(),
                                              path, ""};
    }
  }
  if (!resolved) {
    COMPILER_THROW("load: file not found: " + path);
  }

  std::string canonicalKey = resolved->canonicalPath;

  if (modules_loading_.count(canonicalKey)) {
    COMPILER_THROW("load: circular dependency: " + path);
  }
  modules_loading_.insert(canonicalKey);

  std::string prev_script_dir = current_script_dir_;
  std::shared_ptr<BytecodeChunk> chunk;

  std::ifstream file(resolved->canonicalPath);
  if (!file.is_open()) {
    moduleLoadDone(canonicalKey);
    COMPILER_THROW("load: cannot open file: " + resolved->canonicalPath);
  }
  std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  current_script_dir_ =
      std::filesystem::path(!resolved->sourcePath.empty() ? resolved->sourcePath
                                                          : resolved->canonicalPath)
          .parent_path()
          .string();

  auto compiled = ModuleCompilerHook::instance().compileSource(source);
  switch (compiled.status) {
  case SourceCompileStatus::Ok:
    chunk = std::move(compiled.chunk);
    break;
  case SourceCompileStatus::LexError:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: lexer error in " + path + ": " + compiled.error);
  case SourceCompileStatus::ParseError:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: parse error in " + path + ": " + compiled.error);
  case SourceCompileStatus::ParseFailed:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: failed to parse " + path + ": " + compiled.error);
  case SourceCompileStatus::CompileError:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: compilation error in " + path + ": " + compiled.error);
  case SourceCompileStatus::NullChunk:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: compiler returned null chunk for " + path);
  case SourceCompileStatus::NoCompiler:
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: cannot compile " + path + ": " + compiled.error);
  }
  if (!chunk) {
    // Defensive: hook reported Ok without a chunk.
    moduleLoadDone(canonicalKey);
    current_script_dir_ = prev_script_dir;
    COMPILER_THROW("load: compiler returned null chunk for " + path);
  }

  // Register protocol/impl info with the VM. The compiler hook
  // translated the AST declarations into plain descriptors so the
  // runtime never sees AST types.
  for (const auto &protocol : compiled.protocols) {
    std::unordered_set<std::string> methodNames(protocol.methods.begin(), protocol.methods.end());
    registerProtocol(protocol.name, methodNames);
  }
  for (const auto &impl : compiled.impls)
    registerProtocolImpl(impl.traitName, impl.typeName);

  // Keep the chunk alive so closures/functions from this script remain valid
  module_chunks_[canonicalKey] = chunk;

  // Execute in caller's global scope (like executePersistent, not sandboxed)
  // Save caller's execution state
  auto saved_stack = stack;
  auto saved_locals = locals;
  auto saved_frame_count = frame_count_;
  auto saved_frames = frame_arena_;
  const BytecodeChunk *saved_chunk = current_chunk;
  bool saved_exception = has_current_exception_;
  Value saved_exception_val = current_exception_;

  // Record pre-existing globals so we can wrap new function values
  std::unordered_set<std::string> preExistingGlobals;
  for (const auto &[name, value] : globals) {
    preExistingGlobals.insert(name);
  }

  current_chunk = chunk.get();
  const auto *entry = chunk->getFunction("__main__");
  if (!entry) {
    stack = std::move(saved_stack);
    locals = std::move(saved_locals);
    immutable_locals_.clear();
    frame_count_ = saved_frame_count;
    frame_arena_ = std::move(saved_frames);
    current_chunk = saved_chunk;
    has_current_exception_ = saved_exception;
    current_exception_ = saved_exception_val;
    current_script_dir_ = prev_script_dir;
    moduleLoadDone(canonicalKey);
    COMPILER_THROW("load: script " + path + " has no __main__ function");
  }

  while (!stack.empty())
    stack.pop_back();
  locals.clear();
  frame_count_ = 0;
  open_upvalues.clear();
  has_current_exception_ = false;
  current_exception_ = nullptr;

  if (frame_arena_.size() <= frame_count_) {
    frame_arena_.push_back(CallFrame{entry, chunk.get(), 0, 0, 0, false, {}, {}, 0, {}});
  } else {
    frame_arena_[frame_count_] = CallFrame{entry, chunk.get(), 0, 0, 0, false, {}, {}, 0, {}};
  }
  frame_count_++;
  locals.resize(entry->local_count);

  Value exec_result;
  try {
    runDispatchLoop(0);
    if (!stack.empty()) {
      exec_result = stack.back();
      stack.pop_back();
    }
  } catch (...) {
    stack = std::move(saved_stack);
    locals = std::move(saved_locals);
    immutable_locals_.clear();
    frame_count_ = saved_frame_count;
    frame_arena_ = std::move(saved_frames);
    current_chunk = saved_chunk;
    has_current_exception_ = saved_exception;
    current_exception_ = saved_exception_val;
    current_script_dir_ = prev_script_dir;
    moduleLoadDone(canonicalKey);
    throw;
  }

  // Wrap new FunctionObjId globals into closures so they survive chunk switch
  for (auto &[name, val] : globals) {
    if (val.isFunctionObjId() && !preExistingGlobals.count(name)) {
      uint32_t fnIdx = val.asFunctionObjId();
      if (chunk->getFunction(fnIdx)) {
        auto ref = heap_.allocateClosure(GCHeap::RuntimeClosure{.function_index = fnIdx,
                                                                .chunk_index = 0,
                                                                .chunk = chunk.get(),
                                                                .chunk_ref = chunk,
                                                                .module_globals = nullptr,
                                                                .upvalues = {}});
        val = Value::makeClosureId(ref.id);
      }
    }
  }

  // Restore caller's execution state and globals
  stack = std::move(saved_stack);
  locals = std::move(saved_locals);
  immutable_locals_.clear();
  frame_count_ = saved_frame_count;
  frame_arena_ = std::move(saved_frames);
  current_chunk = saved_chunk;
  has_current_exception_ = saved_exception;
  current_exception_ = saved_exception_val;
  current_script_dir_ = prev_script_dir;

  // Restore caller's globals
  if (!globals_stack_.empty()) {
    popGlobals();
  }

  moduleLoadDone(canonicalKey);

  return Value::makeBool(true);
}

Value VM::runInContext(const std::string &source, Value context) {
  pushGlobalsCopy();
  globals_identity_.reset();
  auto old_mirror_id = globals_mirror_object_id_;
  Value old_g = globals["_G"];

  if (context.isNull()) {
    globals.clear();
    auto g_obj = createHostObject();
    globals_mirror_object_id_ = g_obj.id;
    globals["_G"] = Value::makeObjectId(g_obj.id);
  } else if (context.isObjectId()) {
    globals.clear();
    globals_mirror_object_id_ = context.asObjectId();
    globals["_G"] = context;
  } else {
    globals_stack_.pop_back();
    throwError("runInContext: context must be null or object");
    return Value::makeNull();
  }

  std::shared_ptr<BytecodeChunk> chunk;
  {
    auto compiled = ModuleCompilerHook::instance().compileSource(source);
    if (compiled.status != SourceCompileStatus::Ok || !compiled.chunk) {
      popGlobals();
      globals["_G"] = old_g;
      globals_mirror_object_id_ = old_mirror_id;
      return Value::makeNull();
    }
    chunk = std::move(compiled.chunk);
  }

  Value exec_result = execute(*chunk, "__main__");

  popGlobals();
  globals["_G"] = old_g;
  globals_mirror_object_id_ = old_mirror_id;

  return exec_result;
}

void VM::setGlobalThreadSafe(const std::string &name, Value value) {
  std::unique_lock lock(globals_mutex_);
  globals[name] = std::move(value);
}

// A module namespace is identified by the GLOBAL NAME it is published under,
// not by a marker field on the object: object.keys() filters internal keys
// through a hand-maintained predicate, so a field-based marker would either
// leak into scripts or need that list extended.
//
// The name set is populated where a namespace is published, so aliases (the
// same object under two names) and re-publication are handled naturally.
void VM::markModuleNamespace(const Value &value) {
  if (!value.isObjectId())
    return;
  // Record every global name currently bound to this object.
  for (const auto &[name, globalValue] : globals) {
    if (globalValue.isObjectId() && globalValue.asObjectId() == value.asObjectId())
      module_namespace_names_.insert(name);
  }
}

bool VM::isModuleNamespace(const Value &value) const {
  if (!value.isObjectId())
    return false;
  if (module_namespace_names_.empty())
    return false;
  const uint32_t objId = value.asObjectId();
  // The receiver is a namespace when it is the value bound to a name the
  // VM published as a module namespace. The lookup goes through the same
  // chain LOAD_GLOBAL uses (ambient map, base module layer, pushed frames):
  // during a module load the ambient map is the module's sandbox, so a
  // bare `globals` scan would miss the namespace the script sees.
  Value bound;
  for (const auto &name : module_namespace_names_) {
    if (!findGlobalValueByName(name, &bound))
      continue;
    if (bound.isObjectId() && bound.asObjectId() == objId)
      return true;
  }
  return false;
}

std::string VM::moduleNamespaceName(const Value &value) const {
  if (!value.isObjectId())
    return "";
  if (module_namespace_names_.empty())
    return "";
  const uint32_t objId = value.asObjectId();
  Value bound;
  for (const auto &name : module_namespace_names_) {
    if (!findGlobalValueByName(name, &bound))
      continue;
    if (bound.isObjectId() && bound.asObjectId() == objId)
      return name;
  }
  return "";
}

std::optional<Value> VM::getGlobalThreadSafe(const std::string &name) const {
  std::shared_lock lock(globals_mutex_);
  auto it = globals.find(name);
  if (it != globals.end())
    return it->second;
  return std::nullopt;
}

// ============================================================================
// DEBUGGER HOOKS
// ============================================================================

void VM::setBreakpoint(const std::string &file, uint32_t line) {
  debug_breakpoints_[file].insert(line);
}

void VM::clearBreakpoint(const std::string &file, uint32_t line) {
  auto it = debug_breakpoints_.find(file);
  if (it != debug_breakpoints_.end()) {
    it->second.erase(line);
    if (it->second.empty())
      debug_breakpoints_.erase(it);
  }
}

void VM::clearAllBreakpoints() {
  debug_breakpoints_.clear();
}

bool VM::hasBreakpoint(const std::string &file, uint32_t line) const {
  auto it = debug_breakpoints_.find(file);
  return it != debug_breakpoints_.end() && it->second.count(line) > 0;
}

std::vector<VM::DebugFrameInfo> VM::getStackFrames() const {
  std::vector<DebugFrameInfo> frames;
  for (size_t i = 0; i < frame_count_; ++i) {
    auto &frame = frame_arena_[i];
    DebugFrameInfo info;
    if (frame.function) {
      info.function_name = frame.function->name;
      info.source_file = frame.function->source_file;
      auto loc = nearestSourceLocation(*frame.function, frame.ip);
      info.line = loc.line;
      info.column = loc.column;
    }
    info.frame_depth = i;
    frames.push_back(std::move(info));
  }
  return frames;
}

VM::DebugFrameInfo VM::getCurrentFrameInfo() const {
  if (frame_count_ == 0)
    return {};
  auto &frame = frame_arena_[frame_count_ - 1];
  DebugFrameInfo info;
  if (frame.function) {
    info.function_name = frame.function->name;
    info.source_file = frame.function->source_file;
    auto loc = nearestSourceLocation(*frame.function, frame.ip);
    info.line = loc.line;
    info.column = loc.column;
  }
  info.frame_depth = frame_count_ - 1;
  return info;
}

std::vector<VM::DebugVarInfo> VM::getLocals(int depth) {
  std::vector<DebugVarInfo> vars;
  size_t idx = (depth < 0 || static_cast<size_t>(depth) >= frame_count_)
                   ? frame_count_ - 1
                   : static_cast<size_t>(depth);
  if (idx >= frame_count_ || !frame_arena_[idx].function)
    return vars;

  auto &frame = frame_arena_[idx];
  auto *func = frame.function;

  for (uint32_t i = 0; i < func->local_count; ++i) {
    size_t slot = frame.locals_base + i;
    if (slot >= locals.size())
      break;
    DebugVarInfo var;
    if (i < func->param_names.size()) {
      var.name = func->param_names[i];
    } else {
      var.name = "$" + std::to_string(i);
    }
    var.type = getTypeName(locals[slot]);
    var.value = toString(locals[slot]);
    vars.push_back(std::move(var));
  }
  return vars;
}

std::vector<VM::DebugVarInfo> VM::getDebugGlobals() {
  std::vector<DebugVarInfo> vars;
  for (auto &[name, val] : globals) {
    DebugVarInfo var;
    var.name = name;
    var.type = getTypeName(val);
    var.value = toString(val);
    vars.push_back(std::move(var));
  }
  return vars;
}

Value VM::evaluateInFrame(const std::string &expr, int depth) {
  if (expr.empty())
    return Value::makeNull();

  // Check locals first
  size_t idx = (depth < 0 || static_cast<size_t>(depth) >= frame_count_)
                   ? frame_count_ - 1
                   : static_cast<size_t>(depth);
  if (idx < frame_count_ && frame_arena_[idx].function) {
    auto &frame = frame_arena_[idx];
    auto *func = frame.function;
    for (uint32_t i = 0; i < func->local_count; ++i) {
      size_t slot = frame.locals_base + i;
      if (slot < locals.size() && i < func->param_names.size() && func->param_names[i] == expr) {
        return locals[slot];
      }
    }
  }

  // Check globals
  auto git = globals.find(expr);
  if (git != globals.end())
    return git->second;

  auto hit = host_function_globals_.find(expr);
  if (hit != host_function_globals_.end())
    return hit->second;

  return Value::makeNull();
}

bool VM::checkDebugBreak() {
  if (!debugger_attached_ && debug_step_mode_ == DebugStepMode::Continue) {
    return false;
  }

  // Pause requested: consume the flag and break
  if (debug_pause_requested_.exchange(false)) {
    debug_step_mode_ = DebugStepMode::Continue;
    return true;
  }

  if (frame_count_ == 0 || !frame_arena_[frame_count_ - 1].function) {
    return false;
  }

  auto &frame = frame_arena_[frame_count_ - 1];
  auto *func = frame.function;
  auto loc = nearestSourceLocation(*func, frame.ip);
  std::string filename = loc.filename.empty() ? func->source_file : loc.filename;
  bool atBreakpoint = !filename.empty() && loc.line > 0 && hasBreakpoint(filename, loc.line);

  if (debug_step_mode_ == DebugStepMode::StepInto) {
    if (loc.line > 0) {
      debug_step_mode_ = DebugStepMode::Continue;
      if (atBreakpoint) {
        debug_last_break_file_ = filename;
        debug_last_break_line_ = loc.line;
        debug_last_break_depth_ = frame_count_;
      }
      return true;
    }
    return false;
  }

  if (debug_step_mode_ == DebugStepMode::StepOver) {
    if (loc.line > 0 && frame_count_ <= debug_step_frame_depth_) {
      debug_step_mode_ = DebugStepMode::Continue;
      if (atBreakpoint) {
        debug_last_break_file_ = filename;
        debug_last_break_line_ = loc.line;
        debug_last_break_depth_ = frame_count_;
      }
      return true;
    }
    return false;
  }

  if (debug_step_mode_ == DebugStepMode::StepOut) {
    if (loc.line > 0 && frame_count_ < debug_step_frame_depth_) {
      debug_step_mode_ = DebugStepMode::Continue;
      if (atBreakpoint) {
        debug_last_break_file_ = filename;
        debug_last_break_line_ = loc.line;
        debug_last_break_depth_ = frame_count_;
      }
      return true;
    }
    return false;
  }

  // Breakpoint check. Suppression state is only recorded when a break is
  // actually reported, never pre-emptively, otherwise the first hit of a
  // freshly-set breakpoint is swallowed (the pre-check "track" block would
  // mark the current location as already-broken before the check runs).
  if (atBreakpoint) {
    // Suppress repeated hits on the same line when continuing
    bool suppress = (debug_step_mode_ == DebugStepMode::Continue &&
                     filename == debug_last_break_file_ && loc.line == debug_last_break_line_);
    if (suppress) {
      return false;
    }
    debug_last_break_file_ = filename;
    debug_last_break_line_ = loc.line;
    debug_last_break_depth_ = frame_count_;
    return true;
  }

  // Clear same-line suppression when we've moved past the breakpoint line
  // within the same source file at or above the break's frame depth. Never
  // clear while location info is missing or while executing another file's
  // code (e.g. a freshly loaded module's init): otherwise every top-level
  // `use` clears the state and re-fires the previous breakpoint.
  if (debug_step_mode_ == DebugStepMode::Continue && debug_last_break_line_ > 0 &&
      frame_count_ <= debug_last_break_depth_ && !filename.empty() &&
      filename == debug_last_break_file_ && loc.line > 0 && loc.line != debug_last_break_line_) {
    debug_last_break_line_ = 0;
    debug_last_break_file_.clear();
    debug_last_break_depth_ = 0;
  }

  return false;
}

void VM::attachDebugger() {
  debugger_attached_ = true;
}

void VM::detachDebugger() {
  debugger_attached_ = false;
  debug_step_mode_ = DebugStepMode::Continue;
  debug_breakpoints_.clear();
}

// ============================================================================
// Inline Cache Implementation
// ============================================================================

VM::ArrayInlineCache &VM::getArrayInlineCache(uint32_t array_id, uint32_t ip) {
  uint64_t key = (static_cast<uint64_t>(array_id) << 32) | ip;
  auto &cache = array_inline_cache_[key];
  return cache;
}

VM::PropertyInlineCache &VM::getPropertyInlineCache(uint32_t object_id, uint32_t name_id) {
  uint64_t key = (static_cast<uint64_t>(object_id) << 32) | name_id;
  auto &cache = property_inline_cache_[key];
  return cache;
}

VM::IteratorInlineCache &VM::getIteratorInlineCache(uint32_t iterator_id) {
  uint64_t key = iterator_id;
  auto &cache = iterator_inline_cache_[key];
  return cache;
}

VM::StringInlineCache &VM::getStringInlineCache(uint32_t string_id, uint32_t ip) {
  uint64_t key = (static_cast<uint64_t>(string_id) << 32) | ip;
  auto &cache = string_inline_cache_[key];
  return cache;
}

void VM::invalidateArrayInlineCache(uint32_t array_id) {
  for (auto it = array_inline_cache_.begin(); it != array_inline_cache_.end();) {
    if ((it->first >> 32) == array_id) {
      it = array_inline_cache_.erase(it);
    } else {
      ++it;
    }
  }
}

void VM::invalidatePropertyInlineCache(uint32_t object_id, uint32_t name_id) {
  uint64_t key = (static_cast<uint64_t>(object_id) << 32) | name_id;
  property_inline_cache_.erase(key);
}

void VM::invalidateIteratorInlineCache(uint32_t iterator_id) {
  iterator_inline_cache_.erase(iterator_id);
}

void VM::trimInlineCaches() {
  if (array_inline_cache_.size() > MAX_INLINE_CACHE_SIZE) {
    // Remove entries with fewest hits
    std::vector<std::pair<uint64_t, uint32_t>> entries;
    entries.reserve(array_inline_cache_.size());
    for (auto &[key, cache] : array_inline_cache_) {
      entries.emplace_back(key, cache.hits);
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto &a, const auto &b) { return a.second < b.second; });

    size_t to_remove = array_inline_cache_.size() - MAX_INLINE_CACHE_SIZE / 2;
    for (size_t i = 0; i < to_remove; ++i) {
      array_inline_cache_.erase(entries[i].first);
    }
  }

  if (property_inline_cache_.size() > MAX_INLINE_CACHE_SIZE) {
    std::vector<std::pair<uint64_t, uint32_t>> entries;
    entries.reserve(property_inline_cache_.size());
    for (auto &[key, cache] : property_inline_cache_) {
      entries.emplace_back(key, cache.hits);
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto &a, const auto &b) { return a.second < b.second; });

    size_t to_remove = property_inline_cache_.size() - MAX_INLINE_CACHE_SIZE / 2;
    for (size_t i = 0; i < to_remove; ++i) {
      property_inline_cache_.erase(entries[i].first);
    }
  }
}

void VM::traceInstruction(const Instruction &inst, const BytecodeFunction *func, size_t frame_depth,
                          size_t ip) const {
  if (!trace_execution_)
    return;

  std::string funcName = func ? func->name : "<unknown>";
  std::string opcodeName = ::havel::compiler::BytecodeDisassembler::opcodeToString(inst.opcode);

  // Get current fiber/goroutine info
  std::string fiberInfo;
  if (current_executing_fiber_) {
    fiberInfo = std::format(" goroutine={}({})", current_executing_fiber_->id,
                            current_executing_fiber_->name);
  }

  // Get source location
  std::string sourceLoc;
  if (func && ip < func->instruction_locations.size()) {
    const auto &loc = func->instruction_locations[ip];
    if (loc.line > 0) {
      if (!loc.filename.empty()) {
        sourceLoc = std::format(" @{}:{}:{}", loc.filename, loc.line, loc.column);
      } else {
        sourceLoc = std::format(" @{}:{}", loc.line, loc.column);
      }
    }
  }

  // Print frame depth prefix
  std::string indent(frame_depth * 2, ' ');

  // Print opcode
  std::ostringstream oss;
  oss << indent << "[TRACE]" << fiberInfo << " frame=" << frame_depth << " ip=" << ip << " "
      << opcodeName << sourceLoc;

  // Print operands if any
  if (!inst.operands.empty()) {
    oss << " operands=[";
    for (size_t i = 0; i < inst.operands.size(); ++i) {
      if (i > 0)
        oss << ", ";
      oss << inst.operands[i].toString();
    }
    oss << "]";
  }

  // Output directly to stderr - trace should work regardless of debug log level
  fprintf(stderr, "%s\n", oss.str().c_str());
}

} // namespace havel::compiler

// Trace helper methods
void havel::compiler::VM::traceGC(const std::string &message) const {
  if (!trace_gc_)
    return;
  fprintf(stderr, "[TRACE:GC] %s\n", message.c_str());
}

void havel::compiler::VM::traceScheduler(const std::string &message) const {
  if (!trace_scheduler_)
    return;
  fprintf(stderr, "[TRACE:SCHED] %s\n", message.c_str());
}

void havel::compiler::VM::traceCall(const std::string &message) const {
  if (!trace_calls_)
    return;
  fprintf(stderr, "[TRACE:CALL] %s\n", message.c_str());
}

void havel::compiler::VM::traceGlobal(const std::string &message) const {
  if (!trace_globals_)
    return;
  fprintf(stderr, "[TRACE:GLOBAL] %s\n", message.c_str());
}

void havel::compiler::VM::traceChannel(const std::string &message) const {
  if (!trace_channels_)
    return;
  fprintf(stderr, "[TRACE:CHAN] %s\n", message.c_str());
}

void havel::compiler::VM::traceHotkey(const std::string &message) const {
  if (!trace_hotkeys_)
    return;
  fprintf(stderr, "[TRACE:HOTKEY] %s\n", message.c_str());
}

void havel::compiler::VM::traceWhen(const std::string &message) const {
  if (!trace_when_)
    return;
  fprintf(stderr, "[TRACE:WHEN] %s\n", message.c_str());
}

void havel::compiler::VM::traceAsync(const std::string &message) const {
  if (!trace_async_)
    return;
  fprintf(stderr, "[TRACE:ASYNC] %s\n", message.c_str());
}
