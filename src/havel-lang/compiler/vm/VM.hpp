#include "havel-lang/common/Export.hpp"
#pragma once

#include <iostream>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string_view>
#include <functional>
#include <memory>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <shared_mutex>
#include <span>
#include <stack>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <thread>
#include <mutex>
#include <queue>

#include "../core/BytecodeIR.hpp"
#include "../core/Backend.hpp"
#include "../core/RuntimeProfiler.hpp"
#include "../gc/GC.hpp"
#include "../../runtime/concurrency/Scheduler.hpp"
#include "../runtime/EventQueue.hpp"
#include "VMImage.hpp"
#include "../../runtime/HostContext.hpp"
#include "../../runtime/ModuleLoader.hpp"

namespace havel {
class Loader;
}

#include "utils/RobinHoodHashMap.hpp"
#include "../../../utils/Logger.hpp" // tier-manager debug output
#include "../runtime/EventQueue.hpp"

namespace havel::compiler {

// Forward declarations
class Fiber;
class Scheduler;
class WatcherRegistry;
enum class FiberPriority : uint8_t;
enum class HotkeyPolicy : uint8_t;
using CallbackId = uint32_t;
constexpr CallbackId INVALID_CALLBACK_ID = 0;

} // close havel::compiler

namespace havel::errors {
struct HavelError;
} // close havel::errors

namespace havel::compiler {

// Error handling with stack traces
struct ScriptThrow final {
  Value value;
};

// JIT coroutine signal — thrown by JIT runtime stubs to exit native code
// when a coroutine/scheduler opcode (YIELD, AWAIT, GO_ASYNC, FIBER_SLEEP,
// YIELD_RESUME) requires returning control to the scheduler.
// executeCompiled() catches this and translates it into a suspension request.
struct JitCoroutineSignal final {
  enum class Op : uint8_t {
    YIELD,        // YIELD opcode hit
    YIELD_RESUME, // YIELD_RESUME opcode hit
    AWAIT,        // FIBER_AWAIT opcode hit
    GO_ASYNC,     // GO_ASYNC opcode hit
    SLEEP,        // FIBER_SLEEP opcode hit
  };
  Op op;
  Value value; // The value involved (yield value, awaitable, function ref, ms)
};

struct ScriptError final {
  Value value;
  std::string message;
  std::string stackTrace;
  uint32_t line = 0;
  uint32_t column = 0;

  ScriptError(Value val, const std::string &msg, const std::string &trace, uint32_t ln = 0,
              uint32_t col = 0)
      : value(std::move(val)), message(msg), stackTrace(trace), line(ln), column(col) {}

  const char *what() const noexcept { return message.c_str(); }

  // Note: toHavelError() implementation moved to .cpp to avoid Qt moc issues
};

// ============================================================================
// LAZY MODULE LOADING
struct ModuleDescriptor {
  std::string name;
  std::function<void(struct VMApi &)> initFn;
  bool loaded = false;
  std::vector<std::string> aliases;
};

// ============================================================================
// VM EXECUTION RESULT
//
// Result of executing a single bytecode instruction in a Fiber

// A pre-resolved direct function call that bypasses VM dispatch.
// Used by the hotkey fast path: instead of spawning a goroutine and
// running the bytecode dispatch loop, we iterate these calls directly.
struct DirectCall {
  uint32_t host_func_idx;
  std::vector<Value> args;
};

// A sequence of direct calls for a host-only hotkey callback.
struct DirectCallThunk {
  std::vector<DirectCall> calls;
};

// ============================================================================
struct VMExecutionResult {
  enum Type : uint8_t {
    YIELD,      // Instruction completed normally, return value on stack
    SUSPENDED,  // Fiber suspended (waiting for event), state frozen
    RETURNED,   // Function returned, value in result_value
    THREW,      // Exception thrown, message in error_message
    DEBUG_BREAK // Breakpoint hit, debugger should take control
  };

  Type type;
  Value result_value;        // For YIELD or RETURNED
  std::string error_message; // For THREW

  // Default constructor
  VMExecutionResult();

  // Convenience constructors
  static VMExecutionResult Yielded(const Value &value) {
    VMExecutionResult r;
    r.type = YIELD;
    r.result_value = value;
    return r;
  }

  static VMExecutionResult Suspended() {
    VMExecutionResult r;
    r.type = SUSPENDED;
    r.result_value = Value();
    return r;
  }

  static VMExecutionResult Returned(const Value &value) {
    VMExecutionResult r;
    r.type = RETURNED;
    r.result_value = value;
    return r;
  }

  static VMExecutionResult Error(const std::string &msg) {
    VMExecutionResult r;
    r.type = THREW;
    r.error_message = msg;
    r.result_value = Value();
    return r;
  }

  static VMExecutionResult DebugBreak() {
    VMExecutionResult r;
    r.type = DEBUG_BREAK;
    r.result_value = Value();
    return r;
  }
};

struct VMConfig {
  // Heap / GC
  uint64_t heap_min_bytes = 64 * 1024 * 1024;
  uint64_t heap_max_bytes = 4ULL * 1024 * 1024 * 1024;
  size_t gc_budget = 65536;
  bool gc_incremental = true;
  bool gc_stop_the_world = true;
  size_t gc_full_collection_interval = 8;
  uint8_t gc_promotion_age = 2;

  // Call / stack limits
  size_t max_call_depth = 16384;
  size_t max_stack_depth = 1 << 20;
  uint64_t max_instructions = 0;

  // Scheduler / goroutine
  uint64_t goroutine_tick_instructions = 10000;
  uint64_t goroutine_hotkey_tick_instructions = 100000;

  // Tiering (JIT). Zero means "use the HAVEL_TIER1_THRESHOLD /
  // HAVEL_TIER2_THRESHOLD environment defaults" so operators can tune
  // thresholds without recompiling; an explicit nonzero value wins.
  bool tiering_enabled = false;
  uint64_t tier1_threshold = 0;
  uint64_t tier2_threshold = 0;
  bool tier2_flush_on_shutdown = false;

  // JIT Debug
  bool debugJIT = false;

  // Timer check interval (instructions between timer checks)
  size_t timer_check_interval = 1000;

  // Self-hosted modules
  std::string self_hosted_modules_path;

  // Headless mode - skip hardware initialization
  bool headlessMode = false;
};

class HAVEL_EXPORT VM : public BytecodeInterpreter {
public:
  // Timer check callback - called periodically during script execution
  using TimerCheckFunction = std::function<void()>;
  using HotTraceCallback = std::function<void(const BytecodeFunction &, uint32_t, uint64_t)>;

  class GCRoot {
  public:
    GCRoot() = default;
    GCRoot(VM &vm, const Value &value) : vm_(&vm) { id_ = vm.pinExternalRoot(value); }
    GCRoot(const GCRoot &) = delete;
    GCRoot &operator=(const GCRoot &) = delete;
    GCRoot(GCRoot &&other) noexcept : vm_(other.vm_), id_(other.id_) {
      other.vm_ = nullptr;
      other.id_ = 0;
    }
    GCRoot &operator=(GCRoot &&other) noexcept {
      if (this == &other) {
        return *this;
      }
      reset();
      vm_ = other.vm_;
      id_ = other.id_;
      other.vm_ = nullptr;
      other.id_ = 0;
      return *this;
    }
    ~GCRoot() { reset(); }

    std::optional<Value> get() const {
      if (!vm_ || id_ == 0) {
        return std::nullopt;
      }
      return vm_->externalRootValue(id_);
    }

    void reset() {
      if (vm_ && id_ != 0) {
        vm_->unpinExternalRoot(id_);
      }
      vm_ = nullptr;
      id_ = 0;
    }

  private:
    VM *vm_ = nullptr;
    uint64_t id_ = 0;
  };

  enum class DebugStepMode : uint8_t { Continue, StepInto, StepOver, StepOut };

private:
  struct TryHandler {
    uint32_t catch_ip = 0;
    uint32_t finally_ip = 0;        // 0 if no finally block
    uint32_t finally_return_ip = 0; // Where to go after finally (catch_ip or re-throw)
    size_t stack_depth = 0;
  };

  struct CallFrame {
    const BytecodeFunction *function = nullptr;
    const BytecodeChunk *chunk = nullptr;
    size_t ip = 0;
    size_t locals_base = 0;
    uint32_t closure_id = 0;
    bool owns_globals = false;
    // Module-global keys this frame (or a same-module callee) wrote and
    // persisted to the shared module_globals map. On return, these keys are
    // copied from the shared map into the caller's restored globals copy so
    // nested same-module writes are not lost (see doReturn refresh).
    std::vector<std::string> written_globals;
    std::vector<TryHandler> try_stack;
    size_t stack_depth = 0;         // Expression stack depth at call time
    std::vector<Value> defer_stack; // Deferred closures to execute on scope exit
  };

public:
  // Operand stack. Flat vector instead of std::stack (deque-backed):
  // deque chunk allocation showed as kernel clear_pages + per-op overhead
  // in dispatch profiles (push 4%, pop 2.7%). The vector keeps capacity
  // across calls; save/restore copies are contiguous memcpy-able.
  // Stack-op mapping: push->push_back, pop->pop_back, top->back.
  std::vector<Value> stack;
  std::vector<Value> locals;
  std::vector<CallFrame> frame_arena_;
  size_t frame_count_ = 0;
  // CALL argument scratch pool, keyed by frame depth. CALL builds its
  // argument vector in pool[depth] and MOVES it out into doCall's by-value
  // parameter, so nested calls (which run at a deeper frame_count_) use a
  // different slot and cannot alias. Slots keep their capacity across calls,
  // eliminating the per-CALL heap allocation of a fresh std::vector<Value>
  // (2M-iteration closure benchmark: ~2M mallocs).
  std::vector<std::vector<Value>> call_arg_pool_;
  // Memoize the temporary closures doCall allocates for FunctionObjId
  // callees. The temp closure's identity is (function index, parent
  // module_globals pointer) - nothing else varies - so a repeated global-fn
  // call reuses the memoized closure instead of allocating a fresh
  // RuntimeClosure per call (a 2M-iteration plain-fn loop allocated ~2M
  // closures: one heap mutex pair, hash insert, ages bookkeeping and a page
  // of memory each time).
  std::unordered_map<uint64_t, uint32_t> foid_closure_memo_;
  static uint64_t foidMemoKey(uint32_t function_index, const void *globals_ptr) {
    return (static_cast<uint64_t>(function_index) << 32) ^
           (reinterpret_cast<uintptr_t>(globals_ptr) >> 3);
  }
  inline std::vector<Value> takeCallArgScratch() {
    call_arg_pool_.resize(std::max(call_arg_pool_.size(), frame_count_ + 2));
    auto &slot = call_arg_pool_[frame_count_];
    if (!slot.empty())
      slot.clear();
    return std::move(slot);
  }
  int bc_execute_depth_ = 0;
  GCHeap heap_;
  std::unordered_map<uint32_t, std::shared_ptr<GCHeap::UpvalueCell>> open_upvalues;
  // Boxed-local support: functions whose locals were captured at runtime by
  // the CLOSURE opcode. Derived from actual captures - no compiler-side list
  // to keep in sync. The tiering gate refuses these functions because
  // compiled code writes flat slots and would diverge from the box cells.
  std::unordered_set<const BytecodeFunction *> functions_with_captured_locals_;
  bool functionCapturesLocals(const BytecodeFunction *f) const {
    return functions_with_captured_locals_.count(f) != 0;
  }
  std::unordered_map<std::string, Value> globals;
  mutable std::shared_mutex globals_mutex_; // Thread-safe access to globals
  // Thread-safe module loading: protects modules_loading_ and coordinates
  // concurrent loads of the same module (goroutine + main fiber).
  std::mutex modules_loading_mutex_;
  std::condition_variable modules_loading_cv_;
  std::unordered_set<std::string> modules_loading_;   // Circular dependency detection
  std::unordered_set<std::string> immutable_globals_; // val-declared globals
  std::unordered_set<uint32_t> immutable_locals_;     // val-declared local indices (per-frame)
  // Global names whose value is a module namespace. A module namespace has
  // a closed member set: every function and constant it publishes is a
  // field of the namespace object, so an unknown member name on it is an
  // authoring error rather than a missing key. Kept VM-side (not as a
  // field on the object) so the marker never shows up in object.keys().
  std::unordered_set<std::string> module_namespace_names_;
  utils::RobinHoodHashMap<std::string, BytecodeHostFunction> host_functions;
  // Registration metadata keyed by the same name as host_functions. The
  // std::function cannot carry arity or an owner, so they are recorded here at
  // registration time and read back by the debugger.
  utils::RobinHoodHashMap<std::string, HostFunctionMeta> host_function_meta_;
  // Module label stamped onto every host function registered while this is set.
  // The runtime dispatch sites set it around each module/plugin/bridge
  // registration, which is the only place the owner is actually known.
  std::string host_module_scope_ = "vm";
  // Nesting depth of active HostModuleScope instances. Non-zero exactly
  // while a module/plugin is registering, which is when its namespace
  // object is published via setGlobal.
  int host_module_scope_depth_ = 0;
  std::vector<std::string> host_function_names_; // Index -> name mapping
  std::unordered_set<uint32_t>
      host_function_wants_self_; // Host function indices whose first param is "self"
  utils::RobinHoodHashMap<std::string, Value> host_function_globals_; // Name -> HostFuncId Value
  // Module-import wrapper metadata: wrapper name -> {source module key, field path}.
  // The wrapper NAME is an ambiguous concatenation ($module_fn_<key>_<field>),
  // so serializeGlobals must NOT re-parse it; it reads this table instead.
  std::unordered_map<std::string, std::pair<std::string, std::string>> host_module_wrapper_meta_;
  std::unordered_map<std::string, uint64_t> host_function_gc_roots_;
  // Roots owned by the VM for its whole lifetime, released at shutdown.
  std::vector<uint64_t> tracked_external_roots_; // Name -> pinned GC root ID
  std::unordered_map<std::string, uint64_t>
      module_cache_gc_roots_; // Module key -> pinned GC root for cached exports
  // Persistent class registry: class name -> class prototype object
  // Survives globals map changes (execute_persistent, function calls, etc.)
  std::unordered_map<std::string, Value> class_registry_;
  std::vector<std::shared_ptr<std::unordered_map<std::string, Value>>>
      imported_module_globals_; // GC root for wrapped module functions
  // Spawn-time globals snapshot per goroutine closure id. Restored in
  // startGoroutineCall so a goroutine's first run resolves globals against
  // the module scope that was active at spawn, not whatever map is ambient
  // at first-pick (module-cache fixup may reassign the closure's module_globals).
  std::unordered_map<uint32_t, std::shared_ptr<std::unordered_map<std::string, Value>>>
      spawn_globals_snapshot_;

  // Function properties support (fn.prop = value for static state, memoization, etc.)
  std::unordered_map<uint32_t, ObjectRef>
      function_properties_; // function_index -> properties object
  uint32_t bind_count_ = 0;
  std::unordered_map<uint32_t, ObjectRef> closure_properties_; // closure_id -> properties object
  std::unordered_map<uint32_t, ObjectRef>
      hostfunc_properties_; // host_func_idx -> properties object
  std::unordered_map<CallbackId, DirectCallThunk> direct_call_thunks_;

  bool has_current_exception_ = false;
  Value current_exception_ = nullptr;

  // Module exports for END_MODULE opcode
  Value module_exports_;

  // Module system: delegate path resolution + caching to canonical ModuleLoader
  // Circular dependency detection still in VM
  std::string
      current_script_dir_; // Directory of the currently executing script (for relative imports)
  // Keep module BytecodeChunks alive so exported closures can reference them
  std::unordered_map<std::string, std::shared_ptr<BytecodeChunk>> module_chunks_;
  // Authoritative module-globals map per module chunk: the post-__main__
  // snapshot every $module_fn_ wrapper and re-pointed closure shares.
  // Closures created during __main__ (or aliases of them captured into
  // per-factory snapshot copies) can carry a stale/NULL module_globals;
  // they resolve their module's map through this registry instead, so
  // lazily-built module state (pratt's BP_TABLE) has exactly one home
  // regardless of which closure alias a call site found.
  std::unordered_map<const BytecodeChunk *, std::shared_ptr<std::unordered_map<std::string, Value>>>
      module_globals_by_chunk_;
  std::shared_ptr<std::unordered_map<std::string, Value>>
  moduleGlobalsForChunk(const BytecodeChunk *chunk) const {
    if (!chunk)
      return nullptr;
    auto it = module_globals_by_chunk_.find(chunk);
    return it == module_globals_by_chunk_.end() ? nullptr : it->second;
  }
  // The sidecar a closure reads module state through: its own when set,
  // else the chunk-registry map. Callers must treat a still-null result
  // as "no module map" (main-chunk code, unregistered chunks).
  std::shared_ptr<std::unordered_map<std::string, Value>>
  closureModuleGlobals(const GCHeap::RuntimeClosure *closure) const {
    if (!closure)
      return nullptr;
    if (closure->module_globals)
      return closure->module_globals;
    return moduleGlobalsForChunk(closure->chunk);
  }
  // Keep the main chunk alive so hotkey/event callbacks can execute after __main__ returns
  std::shared_ptr<BytecodeChunk> main_chunk_;
  // Keep REPL chunks alive so closures/functions from previous lines remain valid
  std::vector<std::shared_ptr<BytecodeChunk>> repl_chunks_;
  // Keep persistent execution chunks alive so function objects remain valid
  std::vector<std::shared_ptr<BytecodeChunk>> persistent_chunks_;

  // Canonical module loader for path resolution and caching
  ModuleLoader moduleLoader_;

  // Path to directory containing self-hosted module bytecode (e.g., "out/")
  std::string self_hosted_modules_path_;

  // Plugin loader for dynamic .so module discovery
  havel::Loader *pluginLoader_ = nullptr;

  // Native plugins whose register_fn is currently executing on this stack.
  // Eager stdlib plugins (object, string, math, array, ...) call
  // vm.loadModule("<own name>") from inside register_fn to merge their
  // Havel-script export set. Without this guard that call re-enters the
  // native-plugin branch below, re-runs register_fn, and recurses forever
  // until stack overflow (SIGSEGV). When a plugin is mid-registration we
  // fall through to Havel-script resolution instead.
  std::unordered_set<std::string> native_plugin_in_progress_;

  // Resolution cache to avoid repeated ModuleLoader::resolve() filesystem stats
  // Key: module path, Value: empty string = not found, non-empty = resolved canonical path
  std::unordered_map<std::string, std::string> module_resolution_cache_;

  // Lazy module registry — descriptors are registered at startup,
  // init functions are called on first use (import/access)
  std::unordered_map<std::string, ModuleDescriptor> lazy_modules_;

  // A frame on the globals stack: the map that was swapped out plus the
  // module-globals identity that was active at swap time. Identity lets
  // call sites skip the full-map copy when a call stays inside one module.
  // Fields keep the pair names (.first/.second) so existing access sites
  // read unchanged. fiber_restored marks frames (re)installed wholesale
  // by loadFiberState's globals_stack_ repair: such frames hold deep
  // copies taken at suspension time and can be OLDER than live ambient
  // writes (see popGlobals' stale-frame guard).
  struct GlobalsFrame {
    std::unordered_map<std::string, Value> first;
    std::shared_ptr<std::unordered_map<std::string, Value>> second;
    bool fiber_restored = false;
    Fiber *owner = nullptr;
    // True when the ambient installed for this frame is cache-managed
    // (VM-OPT-001 save-and-swap): popGlobals parks it back into
    // ambient_cache_ instead of dropping it. False for the module-fn
    // host-wrapper path, whose epilogue wholesale move-assigns the
    // ambient into the sidecar and would poison a cache entry.
    bool ambient_cached = false;
  };
  std::vector<GlobalsFrame> globals_stack_;
  // Identity (which module_globals shared_ptr) of the map currently
  // installed as `globals` — null for the engine-main map. Restored from
  // globals_stack_ frames on pop.
  std::shared_ptr<std::unordered_map<std::string, Value>> globals_identity_;

  // Shared, lazily-built base layer every module context can read: the
  // object-typed namespace entries of the engine-main map (fs, sys,
  // math, ...). Module sidecar maps hold only their OWN names; global
  // reads resolve host functions through host_function_globals_ (already
  // in the chain) and these namespace objects through the base - with no
  // per-module seeding. The old seeding copied ~1200 host fns + objects
  // into every module map, bloating sidecars to ~1600-2000 entries so
  // every identity-mismatched cross-module call copied the whole map
  // into the ambient (~100-400us per call; ~80% of the self-hosted
  // parse's CPU - see scripts/benchmarks/README.md).
  std::shared_ptr<const std::unordered_map<std::string, Value>> baseModuleGlobals_;
  const std::unordered_map<std::string, Value> *baseModuleGlobals() const {
    return baseModuleGlobals_.get();
  }

  // VM-OPT-001 save-and-swap: per-sidecar parked ambients. After a
  // module's first install, its ambient map lives here between calls,
  // so every later install/pop of that module is an O(1) swap instead
  // of an O(n) map copy. Keyed by the sidecar shared_ptr itself
  // (owner_less): the key cannot dangle, and entries for reloaded
  // modules simply become unreachable. GC posture matches the existing
  // globals_stack_ snapshots: not directly scanned; liveness flows
  // through the sidecars, which STORE_GLOBAL dual-writes keep
  // authoritative. Same class of (bounded, pre-existing) over-retention
  // as the pushed frames.
  std::map<std::shared_ptr<std::unordered_map<std::string, Value>>,
           std::unordered_map<std::string, Value>, std::owner_less<>>
      ambient_cache_;

  // Identity-gated module-globals install, shared by every cross-module
  // call site: doCall's closure path, the JIT-compiled callee path,
  // the module-fn host wrapper, and TAIL_CALL's frame reuse. Returns
  // true when the caller owns the restore (popGlobals on exit); a
  // same-module call returns false and stays O(1) - STORE_GLOBAL
  // dual-writes keep the ambient and the shared map in sync.
  // `push=false` is TAIL_CALL frame reuse only: the frame already owns
  // its globals push and just the map contents are swapped.
  // `use_cache=false` is the module-fn host wrapper only: its epilogue
  // move-assigns the whole ambient into the sidecar before popping, so
  // its frames are flagged !ambient_cached and their ambients are
  // dropped at pop (the sidecar is the synced authority) instead of
  // parked - parking a post-steal ambient would poison the cache.
  bool installModuleGlobals(const std::shared_ptr<std::unordered_map<std::string, Value>> &target,
                            bool push = true, bool use_cache = true) {
    if (!target || target == globals_identity_) {
      return false;
    }
    if (push) {
      pushGlobalsMove();
    }
    if (use_cache) {
      auto it = ambient_cache_.find(target);
      if (it != ambient_cache_.end()) {
        // O(1): park-then-swap. The cache entry goes empty; pop's stash
        // (keyed by the identity at pop time, so TAIL_CALL chains park
        // under the right module) refills it.
        globals.swap(it->second);
      } else {
        // First install of this module: one copy, and prime the slot so
        // the pop stash has an entry to fill.
        globals = *target;
        ambient_cache_[target];
      }
      if (push) {
        globals_stack_.back().ambient_cached = true;
      }
    } else {
      globals = *target;
    }
    globals_identity_ = target;
    return true;
  }

  // Swap `globals` + identity onto the stack as one unit (moving the
  // map). Restores via popGlobals().
  void pushGlobalsMove() {
    globals_stack_.push_back(
        {std::move(globals), globals_identity_, false, current_executing_fiber_});
  }
  // Same, but leaves `globals` intact (module-sandbox entry wants a copy).
  void pushGlobalsCopy() {
    globals_stack_.push_back({globals, globals_identity_, false, current_executing_fiber_});
  }
  void popGlobals() {
    auto &frame = globals_stack_.back();
    // Stale-frame guard: loadFiberState's globals_stack_ repair can
    // (re)install suspension-time copies of the engine-main scope into
    // the live globals stack (tagged fiber_restored). Such a frame can be
    // OLDER than writes the main fiber made while a goroutine was parked
    // (loop accumulators, counters); restoring it wholesale clobbers
    // those writes back to spawn-time values and scatters later writes
    // across orphaned copies. When a fiber-restored frame and the current
    // ambient are BOTH engine-main lineage (null identity), merge the
    // fresher current writes into the frame before restoring. Frames
    // pushed by real module/loader calls are never tagged, so their pops
    // behave exactly as before - module sandboxes stay untouched.
    const bool engine_main_both = (!frame.second && !globals_identity_);
    const bool foreign_pop = engine_main_both && frame.owner && current_executing_fiber_ &&
                             frame.owner != current_executing_fiber_;
    if (foreign_pop) {
      for (const auto &[k, v] : frame.first) {
        if (!globals.count(k)) {
          globals.emplace(k, v);
        }
      }
      globals_stack_.pop_back();
      return;
    }
    bool should_merge_into_frame = false;
    if (engine_main_both && frame.fiber_restored) {
      should_merge_into_frame = true;
    }
    if (should_merge_into_frame) {
      for (const auto &[k, v] : globals) {
        frame.first[k] = v;
      }
    }
    // VM-OPT-001 stash: a cache-managed ambient parks under its CURRENT
    // identity (TAIL_CALL chains may have swapped in a different module
    // than the one installed at push time; the identity at pop time is
    // the map's actual owner). The early-return paths above are
    // engine-main lineage only (null identity, never cache-managed).
    if (frame.ambient_cached && globals_identity_) {
      ambient_cache_[globals_identity_].swap(globals);
    }
    globals = std::move(frame.first);
    globals_identity_ = std::move(frame.second);
    globals_stack_.pop_back();
  }
  std::unordered_map<std::string, Value> rootGlobals_;

  // ObjectId of the _G heap object; UINT32_MAX = unset.
  // OBJECT_GET/OBJECT_SET/ITER_NEW check this to delegate to live globals maps.
  uint32_t globals_mirror_object_id_ = UINT32_MAX;

  // Per-site backedge accounting. `count` mirrors the interpreter's
  // per-ip backedge counter; the function-pointer fields cache the
  // per-(function, ip) one-shot events (hot-trace hook, tier-up attempt,
  // tier-2 site dedup) so a hot loop pays them once instead of on every
  // past-threshold iteration. Pointer identity is only a pre-filter: the
  // authoritative dedup stays hot_trace_sites_/tier2_backedge_sites_ and
  // maybeTierUp's name set, which the flags can never pre-suppress a
  // would-fire event for (same fn + same ip = same site key).
  struct BackedgeSiteState {
    uint64_t count = 0;
    const BytecodeFunction *tier1_fn = nullptr; // tier-up attempted here
    const BytecodeFunction *trace_fn = nullptr; // hot-trace hook fired here
    const BytecodeFunction *tier2_fn = nullptr; // tier-2 site deduped here
  };
  std::unordered_map<uint32_t, BackedgeSiteState> backedge_counters_;
  // Low-overhead runtime profiling (TODO #26): lock-free counters feeding
  // tiering decisions and diagnostics; see RuntimeProfiler.hpp.
  RuntimeProfiler profiler_;
  static_assert(RuntimeProfiler::kMaxTrackedFunctions > 0,
                "profiler function index space must exist");

  // Coroutine support (Lua-style coroutines)
  uint32_t current_coroutine_id_ = UINT32_MAX; // Currently executing coroutine (UINT32_MAX = main)
  std::unordered_map<uint32_t, uint32_t> coroutine_to_frame_; // Map coroutine ID to frame index

  // When an operation needs to wait (thread.join, channel.recv, etc)
  // it sets these flags to signal the VM to suspend the current fiber
  bool suspension_requested_ = false;        // True if suspension needed
  uint8_t suspension_reason_ = 0;            // Why is it suspending? (SuspensionReason enum value)
  void *suspension_context_ = nullptr;       // Context pointer (thread_id, channel*, etc)
  Fiber *current_executing_fiber_ = nullptr; // Set when executing inside a fiber context
  std::atomic<bool> jit_yield_requested_{false}; // Scheduler sets this to preempt JIT
  std::function<void()>
      yield_callback_; // Called periodically to allow scheduler goroutine processing
  std::vector<std::function<void()>> shutdown_callbacks_;

  // Track main script goroutine ID for SLEEP handling in simple execute()
  uint32_t main_script_goroutine_id_ = UINT32_MAX;

  // Last suspension info preserved after runDispatchLoop exits
  // Used by processGoroutines to set WaitHandle on the goroutine
  uint8_t last_suspension_reason_ = 0;
  void *last_suspension_context_ = nullptr;

  // Maps thread_id -> Fiber* for fibers suspended on THREAD_JOIN
  // Used to unpark fibers when threads complete
  std::unordered_map<uint32_t, Fiber *> thread_wait_map_;
  mutable std::shared_mutex thread_wait_mutex_;

  // Track the current when block's watcher ID for nested when cleanup
  // When a when block's body executes, this is set to its watcher_id
  // Nested when blocks can then register cleanup for themselves
  uint32_t current_when_watcher_id_ = 0;

  // Thread/timeout/interval result storage for <- await
  std::unordered_map<uint32_t, Value> thread_results_;
  std::unordered_map<uint32_t, Value> timeout_results_;
  std::unordered_map<uint32_t, Value> interval_results_;

  // Closures captured by timer/thread callbacks (invisible to GC otherwise)
  std::unordered_map<uint32_t, CallbackId> interval_captured_closures_;
  std::unordered_map<uint32_t, CallbackId> timeout_captured_closures_;
  std::unordered_map<uint32_t, CallbackId> thread_captured_closures_;

  // Track suspended VM fibers waiting on channel receive
  // Map channel_id -> suspended fiber (for main fiber suspension on channel receive)
  std::unordered_map<uint32_t, Fiber *> channel_wait_map_;
  mutable std::shared_mutex channel_wait_mutex_;

  class EventQueue *event_queue_ = nullptr;
  struct PendingTimerCallback {
    // Either an external-root callback id (has_callback_id) or a closure
    // Value pushed by the Value-form timer producers. See TimerFirePayload.
    CallbackId callback_id = INVALID_CALLBACK_ID;
    Value closure;
    uint32_t timer_id = 0;
    bool is_timeout = false;
    bool has_callback_id = false;
    // The interval's in-flight flag. Cleared once this callback's body
    // has finished, so the interval can schedule its next fire. A null
    // flag (timeouts, callback-id producers) means "nothing to clear".
    std::shared_ptr<std::atomic<bool>> in_flight;
  };
  std::vector<PendingTimerCallback> pending_timer_callbacks_;
  std::mutex pending_timer_mutex_;
  bool timer_handler_registered_ = false;
  void executePendingTimerCallbacks();

  WatcherRegistry *watcher_registry_ = nullptr;
  Scheduler *scheduler_ = nullptr;

  struct SignalBinding {
    std::string name;
    uint32_t func_id;
    size_t ip;
    std::unordered_set<std::string> dependencies;
  };
  std::vector<SignalBinding> signalBindings_;

  void emitVariableChanged(const std::string &var_name);

  // Prototype system - methods on types (String, Array, Object)
  // Maps type name -> method name -> host function index
  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> prototypes_;

  // Method overloading tracker (maps classObjId.methodName -> list of candidate function values)
  std::unordered_map<std::string, std::vector<Value>> overloaded_methods_;

  // Protocol system - protocol declarations and implementations
  // protocol_contracts_: protocol name -> set of required method names
  std::unordered_map<std::string, std::unordered_set<std::string>> protocol_contracts_;
  // protocol_impls_: protocol name -> set of type names that implement it
  std::unordered_map<std::string, std::unordered_set<std::string>> protocol_impls_;
  // type_protocols_: type name -> set of protocol names it implements
  std::unordered_map<std::string, std::unordered_set<std::string>> type_protocols_;

  // Host context for service access (non-owning)
  const HostContext *context_ = nullptr;

  const BytecodeChunk *current_chunk = nullptr;
  bool debug_mode = false;
  bool host_globals_registered_ = false;
  bool prototypes_registered_ = false;
  VMConfig vm_config_{};
  size_t max_call_depth_ = 16384;
  size_t tail_call_depth_ = 0;
  // Return address for coroutine resume / YIELD_RESUME CallerFrame saves.
  // The fast dispatch path advances frame ip BEFORE executeInstruction while
  // the slow loop advances AFTER, so "currentFrame().ip + 1" is only correct
  // in the slow loop. Dispatch sites that know the true return address set
  // this before executeInstruction; the resume branches consume it (-1 = none).
  int32_t pending_call_return_ip_ = -1;
  bool profiling_enabled_ = false;
  bool trace_execution_ = false;
  bool trace_gc_ = false;
  bool trace_scheduler_ = false;
  bool trace_calls_ = false;
  bool trace_globals_ = false;
  bool trace_channels_ = false;
  bool trace_hotkeys_ = false;
  bool trace_when_ = false;
  bool trace_async_ = false;
  std::array<uint64_t, 256> opcode_counts_{};
  uint64_t executed_instructions_ = 0;
  uint64_t max_instructions_ = 0; // 0 = no limit
  // The dispatch counter's value at the last fast-path limit checkpoint.
  // The dispatch counter resets per scheduler tick (beginFastTick), so the
  // delta from this value is what the script ran since the last checkpoint.
  uint64_t fast_path_limit_counter_ = 0;

  // Scheduler time-slice budget for runDispatchFast: when nonzero, the
  // fast dispatch loop returns at its next periodic check (the
  // 8192-instruction backedge hook) once this many instructions ran,
  // so a goroutine tick can hand control back to the scheduler without
  // per-instruction stepping. The driver (processGoroutinesInline /
  // ExecutionEngine) sets it per tick, reads instructions consumed via
  // fastTickConsumed(), and clears it for unbounded (callFunctionSync)
  // execution.
  uint64_t fast_tick_budget_ = 0;
  uint64_t fast_tick_consumed_ = 0;
  // Cross-entry instruction counter for the dispatch loops' periodic
  // accounting (see runDispatchFast). beginFastTick resets it per tick.
  uint64_t dispatch_instr_counter_ = 0;
  // Set by a module-function wrapper when it unwinds because the tick budget
  // expired (rather than completing). doCall/doTailCall read it to suppress
  // the usual result push: the wrapped frame is still live and will push its
  // real result when it eventually returns, so a placeholder here would land
  // on top of the still-active frames' operand stack and corrupt its resume.
  bool budget_unwind_no_result_ = false;
  // A runtime error caught in the fast dispatch loop's execBinaryOp label
  // block, carried out to slow_dispatch_fallback. C++ forbids a goto out of a
  // catch, so the error cannot be raised there; it is stashed and re-raised
  // where the slow path's handlers can route it to the script's `catch`.
  // Cleared when the slow path consumes it, so it cannot resurface on a later
  // fallback.
  bool has_pending_runtime_error_ = false;
  std::string pending_runtime_error_;

  bool fastTickExpired() const { return fast_tick_budget_ != 0; }
  // True once the armed per-tick instruction budget has been consumed. The
  // dispatch loops bare-return at that point without any suspension flag, so
  // nested module wrappers use this to tell a budget cutoff (they must unwind
  // without popping globals_stack_) from real function completion.
  bool tickBudgetExhausted() const {
    return fast_tick_budget_ != 0 && fast_tick_consumed_ >= fast_tick_budget_;
  }
  uint64_t fastTickConsumed() const { return fast_tick_consumed_; }
  void beginFastTick(uint64_t budget) {
    fast_tick_budget_ = budget;
    fast_tick_consumed_ = 0;
    budget_unwind_no_result_ = false;
    // Tick budgets compare against the dispatch loop's instruction
    // counter, which must start fresh per tick (the pump reads the
    // consumed count to time-slice goroutines).
    dispatch_instr_counter_ = 0;
    // The instruction-budget checkpoint tracker is tick-local: it holds
    // the dispatch counter's value at the last periodic checkpoint of
    // THIS tick. It resets with the counter, so a checkpoint's delta
    // measures exactly the instructions run since the previous checkpoint
    // within this tick.
    fast_path_limit_counter_ = 0;
  }
  void endFastTick() {
    fast_tick_budget_ = 0;
    // Account the tick's tail: the instructions run after the last
    // periodic checkpoint. Without this the tail (up to 8191 instructions
    // per tick) would be dropped every tick, and a script that yields
    // every tick could run forever without ever reaching a checkpoint.
    if (max_instructions_ > 0) {
      const uint64_t tail = dispatch_instr_counter_ > fast_path_limit_counter_
                                ? dispatch_instr_counter_ - fast_path_limit_counter_
                                : 0;
      executed_instructions_ += tail;
      if (executed_instructions_ > max_instructions_) {
        throw std::runtime_error("VM instruction limit exceeded (" +
                                 std::to_string(max_instructions_) + ") - possible infinite loop");
      }
    }
  }

  // System object initializer - called after registerDefaultHostGlobals()
  using SystemObjectInitializer = std::function<void(VM *)>;
  SystemObjectInitializer system_object_initializer_;

  // Timer check function - called periodically during execution
  TimerCheckFunction timer_check_func_;
  size_t instructions_since_timer_check_ = 0;
  size_t timer_check_interval_ = 1000;

  // Debugger state
  DebugStepMode debug_step_mode_ = DebugStepMode::Continue;
  std::unordered_map<std::string, std::unordered_set<uint32_t>> debug_breakpoints_;
  bool debugger_attached_ = false;
  bool debug_break_on_step_ = false;
  size_t debug_step_frame_depth_ = 0;
  std::function<void()> debug_break_cb_;
  std::unordered_set<std::string> debug_function_breakpoints_;
  bool debug_break_on_throw_ = false;
  bool debug_break_on_uncaught_ = false;
  std::atomic<bool> debug_pause_requested_{false};
  std::string debug_last_break_file_;
  uint32_t debug_last_break_line_ = 0;
  size_t debug_last_break_depth_ = 0;

  template <typename T> T getValue(const Value &value);
  std::string toStringInternal(const Value &value, std::unordered_set<uint32_t> &visitedIds,
                               int depth);
  const CallFrame &currentFrame() const;
  CallFrame &currentFrame();
  Value getConstant(uint32_t index);

  // State snapshot for re-entrant calls (HOF callbacks)
  struct ExecutionState {
    std::vector<Value> stack;
    std::vector<Value> locals;
    std::vector<CallFrame> frames;
    size_t frame_count = 0;
  };
  ExecutionState saveState() const;
  void restoreState(const ExecutionState &state);

  // Callback queue for non-reentrant execution
  struct PendingCall {
    Value fn;
    std::vector<Value> args;
    Value *result;   // Pointer to store result
    bool *completed; // Flag to signal completion
  };
  std::vector<PendingCall> pending_calls;
  std::mutex pending_calls_mutex_;
  void scheduleCall(const Value &fn, const std::vector<Value> &args, Value &result,
                    bool &completed);
  void processPendingCalls();
  Value callFunctionSync(const Value &fn, const std::vector<Value> &args);
  void executeInstruction(const Instruction &instruction);

  // Inline stack helper declarations - extracted from executeInstruction lambdas
  Value popStack();
  void pushStack(Value value);
  uint32_t toAbsoluteLocal(uint32_t local_index);
  void ensureLocalIndex(uint32_t absolute_index);

  // ===== Boxed (captured) local routing =====
  // A local captured by an inner closure lives in a heap UpvalueCell that is
  // born CLOSED: from its first capture on, the cell is the authoritative
  // storage and the flat slot holds a stale copy only. Every local access in
  // the defining scope therefore consults the box map first (one membership
  // test on an empty map when nothing is captured anywhere) and falls
  // through to the slot otherwise. This is what makes a goroutine's write to
  // an enclosing function-local visible to the parent: both sides read and
  // write the same heap cell, which no fiber snapshot touches.
  // Callers keep the ensureLocalIndex(abs) they already do for the slot path;
  // storeLocalRouted re-ensures defensively.
  Value loadLocalRouted(uint32_t abs) {
    if (!open_upvalues.empty()) {
      auto it = open_upvalues.find(abs);
      if (it != open_upvalues.end() && it->second) {
        return it->second->closed_value;
      }
    }
    return locals[abs];
  }
  void storeLocalRouted(uint32_t abs, const Value &value) {
    if (!open_upvalues.empty()) {
      auto it = open_upvalues.find(abs);
      if (it != open_upvalues.end() && it->second) {
        it->second->closed_value = value;
        heap_.writeBarrier(Value::makeNull(), value);
        return;
      }
    }
    ensureLocalIndex(abs);
    locals[abs] = value;
    heap_.writeBarrier(Value::makeNull(), value);
  }
  // Capture (or reuse) the box cell for an absolute slot, moving the slot's
  // current value into the cell. Stamps the capturing function for the
  // tiering gate. Called from the CLOSURE opcode's captures_local path.
  std::shared_ptr<GCHeap::UpvalueCell> boxLocal(uint32_t abs, uint32_t frame_rel_index);
  void doReturn();

  // Extracted opcode handlers to reduce stack frame size
  void execBinaryOp(const Instruction &instruction);
  void execLogicalOp(OpCode opcode);
  void execNegate();
  void execJump(const Instruction &instruction);
  void execJumpIfFalse(const Instruction &instruction);
  void execJumpIfTrue(const Instruction &instruction);
  bool execCollectionOp(const Instruction &instruction);
  bool execConcurrencyOp(const Instruction &instruction);
  bool execControlFlowOp(const Instruction &instruction);
  bool execBuiltinOp(const Instruction &instruction);

  void doCall(Value callee_value, std::vector<Value> args);

  // Fast path for the computed-goto op_CALL label: handles the common
  // callee shapes (closure / function object / host function) inline,
  // skipping the executeInstruction switch re-dispatch. Exotic callee
  // shapes (callable objects, bound methods, coroutines) return false and
  // the caller falls back to the full CALL case in executeInstruction.
  // Shared with the slow-path CALL case: both use takeCallArgScratch, so
  // arg pooling logic stays in one place.
  inline bool execSimpleCall(uint32_t arg_count) {
    if (stack.size() < static_cast<size_t>(arg_count) + 1) {
      return false; // underflow diagnostics live in the slow path
    }
    // Stack layout: callee pushed first, then args (callee at the bottom
    // of the arg window). The slow-path CALL case pops args then callee.
    const size_t callee_pos = stack.size() - 1 - arg_count;
    Value callee_value = stack[callee_pos];
    if (!callee_value.isClosureId() && !callee_value.isFunctionObjId() &&
        !callee_value.isHostFuncId()) {
      return false;
    }
    // Advance the caller's ip BEFORE doCall: doCall may push frames and
    // reallocate frame_arena_, so the dispatch label must not touch its
    // frm reference afterwards. Do it here while we still only hold an
    // index.
    if (frame_count_ > 0) {
      frame_arena_[frame_count_ - 1].ip++;
    }
    std::vector<Value> args = takeCallArgScratch();
    args.resize(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args[i] = stack[callee_pos + 1 + i];
    }
    stack.resize(callee_pos);
    doCall(std::move(callee_value), std::move(args));
    return true;
  }
  void doTailCall(Value callee_value, std::vector<Value> args);
  void packVariadicArgs(std::vector<Value> &args, const BytecodeFunction *callee);
  void runDispatchLoop(size_t stop_frame_depth);
  void runDispatchFast(size_t stop_frame_depth);
  inline void periodicYieldCheck() {
    if (yield_callback_) {
      yield_callback_();
    }
    if (suspension_requested_) {
      // Suspension requested (e.g., time.sleep), yield to scheduler
      if (yield_callback_) {
        yield_callback_();
      }
    }
  }
  bool handleScriptThrow(const Value &value);
  std::string buildStackTrace(size_t frame_count) const;
  void closeFrameUpvalues(uint32_t locals_base, uint32_t locals_end);

  // Source location helper for error messages
  std::string currentSourceLocation() const;
  // Re-raise a host-side exception with its call site and executing context
  // attached. See the implementation for why re-throwing e.what() verbatim
  // made whole classes of failures undiagnosable.
  [[noreturn]] void rethrowHostError(const std::exception &e) const;
  // Name of the module the current chunk came from ("" for the main
  // script). A host-side error raised inside a module load needs to name
  // the module: the ambient-only-lookup class of defect (see
  // docs/known-issues/setfield-expected-object-early-startup.md) only ever
  // fires from a module scope, so "in module X" is what makes a
  // reproduction identifiable rather than a guess.
  std::string currentModuleName() const {
    if (!current_chunk) {
      return {};
    }
    for (const auto &[name, mc] : module_chunks_) {
      if (mc.get() == current_chunk) {
        return name;
      }
    }
    return {};
  }

  // Rust-style error formatting with source line and arrow
  int64_t toInt(const Value &value) const;
  double toFloat(const Value &value) const;
  bool toBool(const Value &value) const;
  std::optional<std::string> valueAsString(const Value &value) const;
  std::optional<std::string> resolveKey(const Value &value) const;
  bool valuesEqualDeep(const Value &left, const Value &right) const;
  bool valuesEqualDeep(const Value &left, const Value &right,
                       std::unordered_set<uint64_t> &visited_array_pairs,
                       std::unordered_set<uint64_t> &visited_object_pairs) const;

  std::vector<Value> stackValuesForRoots() const;
  std::vector<uint32_t> activeClosureIdsForRoots() const;
  void maybeCollectGarbage();
  // Collection with extra roots: JIT safe-point checkpoints (the tier-1
  // backedge hook) spill the compiled frame's live values (locals +
  // operand stack) as raw words and pass them here, so a mid-native-loop
  // collection sees them. Same gating as maybeCollectGarbage.
  void maybeCollectGarbageWithExtraRoots(const std::vector<Value> &extra_roots);
  // The sanctioned collection point UNDER a live JIT frame: the Cranelift
  // loop checkpoint spills its frame's live values and calls this, so the
  // native_jit_depth_ gate does not apply (that gate exists to defer
  // collections whose roots would be invisible - the checkpoint's spilled
  // roots are visible by construction). Suspend gating still applies.
  void maybeCollectGarbageAtJitCheckpoint(const std::vector<Value> &extra_roots);
  // Cheap probe for JIT safe points: would a collection run right now?
  // (budget exceeded or externally requested, and not suspended.)
  bool gcCollectionPendingPublic() const { return !gcSuspended() && heap_.shouldMaybeCollect(); }
  // C-API string interning: havel_pushstring routes strings through the
  // VM's own heap so every string value shares one id space and one
  // resolver (resolveStringKey). The old C-API side table used a private
  // counter whose ids collided with chunk string-table indices - a host
  // function's literal argument resolved to an unrelated previously
  // pushed string (observed live: settings("AAA","BBB") stored a stale
  // zoom-status JSON as the key).
  uint32_t internHeapString(const std::string &s) { return heap_.allocateString(s).id; }
  void collectGarbage();
  void stepGarbageCollection(size_t work_budget = 128);
  void drainFinalizers();
  void registerDefaultHostFunctions();
  void registerDefaultHostGlobals();
  void registerDefaultPrototypes();
  Value invokeHostFunction(const std::string &name, uint32_t arg_count);

public:
  // Build namespace objects for dotted host function names so scripts can
  // call window.active(), group.list(), etc. Skips prefixes whose global
  // already exists (e.g. "system" handled by registerDefaultHostGlobals).
  void buildNamespaceGlobals();

public:
  // Value utility functions (public for prototype method implementations and JIT bridges)
  int64_t toIntPublic(const Value &value) const { return toInt(value); }
  double toFloatPublic(const Value &value) const { return toFloat(value); }
  bool toBoolPublic(const Value &value) const { return toBool(value); }
  bool valuesEqualDeepPublic(const Value &left, const Value &right) const {
    return valuesEqualDeep(left, right);
  }
  Value callFunctionSyncPublic(const Value &fn, const std::vector<Value> &args) {
    return callFunctionSync(fn, args);
  }
  std::optional<std::string> resolveKeyPublic(const Value &value) const {
    return resolveKey(value);
  }
  void pushStackPublic(Value value) { pushStack(std::move(value)); }
  Value popStackPublic() { return popStack(); }
  // Runtime-ABI helpers for backend bridges (CoreRuntimeExports): the
  // generic binary-op bridge runs execBinaryOp against the shared stack
  // mid-dispatch, so it needs depth inspection, truncation, and the op
  // itself behind public seams.
  size_t stackDepthPublic() const { return stack.size(); }
  void truncateStackPublic(size_t depth) {
    while (stack.size() > depth)
      stack.pop_back();
  }
  void execBinaryOpPublic(const Instruction &instr) { execBinaryOp(instr); }
  size_t getStackSizePublic() const { return stack.size(); }
  void loadFiberStatePublic(Fiber *fiber) { loadFiberState(fiber); }
  void saveFiberStatePublic(Fiber *fiber) { saveFiberState(fiber); }

  // Root provider for SUSPENDED fibers: the GC's root scan covers the VM's
  // live frame state only; a suspended goroutine's saved state (locals,
  // operand stack, return value, callables) holds heap values invisible to
  // every collection - after enough collections they were freed and the
  // fiber's next access failed with 'unknown object id'. The engine
  // installs this once at startup; every collection invokes it.
  void setFiberRootsCallback(std::function<void(std::vector<Value> &)> cb) {
    fiber_roots_callback_ = std::move(cb);
  }

  std::function<void(std::vector<Value> &)> fiber_roots_callback_;
  // Fire yield_callback_ if set (guarded the same way the dispatch loop's
  // periodicYieldCheck does NOT guard: the inline-yield reentrancy guard
  // lives in HavelEngine::processGoroutinesInline, so calling this from a
  // host fn chunked loop while siblings run inline is safe).
  void fireYieldCallbackPublic() {
    if (yield_callback_)
      yield_callback_();
  }
  // Replace top-of-stack with a new value (used when resuming from await)
  void replaceStackTop(Value value) {
    if (!stack.empty()) {
      stack.back() = std::move(value);
    } else {
      pushStack(std::move(value));
    }
  }
  // Deliver a channel/external resume value onto the suspended stack.
  // A channel ITER_NEXT suspension leaves a Pending marker (see ITER_NEXT
  // in VMCollections.cpp); the loop body expects the {first, second, done}
  // iterator-result object, so wrap the delivered value. All resume sites
  // (processGoroutines, resumeGoroutine, HavelEngine, ExecutionEngine)
  // must go through this helper or `for v in ch` reads a null first item.
  // A resume on a closed+drained channel (close unparked the waiter)
  // wraps as done:true so the iteration terminates instead of yielding
  // the null placeholder as a data item.
  //
  // The marker may sit BELOW the stack top: when ITER_NEXT suspends
  // inside a module-fn wrapper (async_mod.parallelMap's collection loop),
  // the wrapper returns null to the outer CALL, whose handler pushes a
  // null result slot ABOVE the marker before the fiber is saved. Scan
  // for the marker instead of assuming it is top-of-stack.
  void deliverResumeValue(Scheduler::AwaitableType type, Value value, uint32_t target_id = 0,
                          bool channel_iter_pending = false) {
    if (type == Scheduler::AwaitableType::CHANNEL_RECV && channel_iter_pending && !stack.empty()) {
      // Unwind the stack looking for the marker (topmost wins; only one
      // channel-iter suspension can be active per fiber). Cap the scan:
      // the marker sits just below the null slots pushed by the CALL
      // unwinding (one per module-wrapper level), so it is near the top.
      std::vector<Value> above;
      bool found = false;
      for (int depth = 0; depth < 16 && !stack.empty(); ++depth) {
        if (stack.back().isPending()) {
          found = true;
          break;
        }
        above.push_back(popStackPublic());
      }
      if (found) {
        bool done = false;
        if (value.isNull() && target_id != 0) {
          Value state =
              invokeHostFunctionDirect("channel_state", {Value::makeChannelId(target_id)});
          done = state.isInt() && state.asInt() == 2;
        }
        auto resultObj = heap_.allocateObject();
        auto *obj = heap_.object(resultObj.id);
        // Value mirrored into first AND second (channels have no keys):
        // the C++ loop compiler's fallback reads result.first while
        // the self-hosted emitter reads result.second.
        (*obj)["first"] = value;
        (*obj)["second"] = std::move(value);
        (*obj)["done"] = Value::makeBool(done);
        replaceStackTop(Value::makeObjectId(resultObj.id));
        // DROP the slots above the marker: they are the null result
        // slots the module-fn wrapper's outer CALL pushed while the
        // suspension unwound (one per wrapper level). The re-dispatch
        // resumes INSIDE the suspended fn, whose next instructions
        // consume the wrapped result at the marker's position; when
        // the fn eventually returns, its RET re-pushes a result into
        // the outer slot (doReturn preserves exactly one value).
        return;
      }
      // No marker within reach: restore whatever was scanned off and
      // fall back to plain replaceStackTop (ordinary receive resume).
      for (auto it = above.rbegin(); it != above.rend(); ++it) {
        pushStack(std::move(*it));
      }
    }
    replaceStackTop(std::move(value));
  }
  // Upvalue/closure access for JIT bridges
  uint32_t currentClosureIdPublic() const { return currentFrame().closure_id; }
  GCHeap::RuntimeClosure *currentClosurePublic() {
    uint32_t id = jit_active_closure_id_ != 0 ? jit_active_closure_id_ : currentFrame().closure_id;
    if (id == 0)
      return nullptr;
    return heap_.closure(id);
  }
  uint32_t setJITActiveClosurePublic(uint32_t closure_id) {
    uint32_t prev = jit_active_closure_id_;
    jit_active_closure_id_ = closure_id;
    return prev;
  }
  Value readLocalPublic(uint32_t abs_index) {
    ensureLocalIndex(abs_index);
    return locals[abs_index];
  }
  void writeLocalPublic(uint32_t abs_index, Value value) {
    ensureLocalIndex(abs_index);
    locals[abs_index] = std::move(value);
  }
  uint32_t toAbsoluteLocalPublic(uint32_t local_index) { return toAbsoluteLocal(local_index); }
  void closeFrameUpvaluesPublic(uint32_t locals_base, uint32_t locals_end) {
    closeFrameUpvalues(locals_base, locals_end);
  }
  size_t currentLocalsBasePublic() const {
    return frame_count_ > 0 ? currentFrame().locals_base : 0;
  }
  const Value *getLocalsPointerPublic(size_t base) const {
    if (base >= locals.size())
      return nullptr;
    return &locals[base];
  }
  void pushFramePublic(const BytecodeFunction *function, size_t ip, size_t locals_base,
                       uint32_t closure_id) {
    if (frame_count_ >= frame_arena_.size()) {
      frame_arena_.push_back(
          CallFrame{function, nullptr, ip, locals_base, closure_id, false, {}, {}, 0, {}});
    } else {
      frame_arena_[frame_count_] =
          CallFrame{function, nullptr, ip, locals_base, closure_id, false, {}, {}, 0, {}};
    }
    frame_count_++;
  }
  size_t currentLocalsSizePublic() const { return locals.size(); }
  std::unordered_map<uint32_t, std::shared_ptr<GCHeap::UpvalueCell>> &openUpvaluesPublic() {
    return open_upvalues;
  }
  void doTailCallPublic(Value callee_value, std::vector<Value> args) {
    doTailCall(std::move(callee_value), std::move(args));
  }

  void setJitTailCall(bool occurred) { jit_tail_call_occurred_ = occurred; }
  bool hasJitTailCall() const { return jit_tail_call_occurred_; }

  // Conditional-hotkey gate, evaluated on EVERY trigger of a persistent
  // hotkey goroutine (not only on its first run). When the condition is false
  // the goroutine is re-parked Suspended+HotkeyWait and false is returned, so
  // its body must not run. Every scheduler loop (VM::execute, ExecutionEngine,
  // HavelEngine) calls this before dispatching a goroutine, so the loops
  // cannot drift — a missed call made a `when` hotkey fire regardless of its
  // condition, and two `when` branches on one key then both ran.
  bool hotkeyConditionAllows(compiler::Scheduler::Goroutine *g);

  const BytecodeFunction *currentFunction() const {
    return frame_count_ > 0 ? frame_arena_[frame_count_ - 1].function : nullptr;
  }
  void runDispatchLoopPublic(size_t stop_frame_depth) { runDispatchLoop(stop_frame_depth); }
  // Run one scheduler tick: drain events, wake sleeping goroutines, then
  // execute a single runnable goroutine. Shared by the engine REPL pump and
  // the self-hosted launcher REPL (bc.tick).
  void tickScheduler(bool wait_for_sleepers = false);
  size_t frameCountPublic() const { return frame_count_; }
  void tryEnterPublic(uint32_t catch_ip, uint32_t finally_ip, size_t stack_depth) {
    currentFrame().try_stack.push_back(TryHandler{.catch_ip = catch_ip,
                                                  .finally_ip = finally_ip,
                                                  .finally_return_ip = 0,
                                                  .stack_depth = stack_depth});
  }
  void tryExitPublic() {
    if (!currentFrame().try_stack.empty())
      currentFrame().try_stack.pop_back();
  }
  Value currentExceptionPublic() const {
    return has_current_exception_ ? current_exception_ : Value::makeNull();
  }
  bool hasCurrentExceptionPublic() const { return has_current_exception_; }
  void setCurrentExceptionPublic(const Value &v) {
    has_current_exception_ = true;
    current_exception_ = v;
  }

  // OBJECT_GET_RAW support — dynamic key lookup with class/parent chain walk
  uint32_t globalsMirrorObjectId() const { return globals_mirror_object_id_; }
  uint64_t objectShapeVersion(uint32_t obj_id) const {
    auto *obj = heap_.object(obj_id);
    return obj ? obj->shape_version.load(std::memory_order_relaxed) : 0;
  }

  uint64_t arrayVersion(uint32_t array_id) const { return heap_.arrayVersion(array_id); }

  uint64_t setVersion(uint32_t set_id) const { return heap_.setVersion(set_id); }

  uint64_t objectLookupVersion(uint32_t obj_id) const {
    uint64_t hash = 1469598103934665603ULL;
    const GCHeap::ObjectEntry *current = heap_.object(obj_id);
    for (size_t depth = 0; current && depth < 8; ++depth) {
      const uint64_t version = current->shape_version.load(std::memory_order_relaxed);
      hash ^= version + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
      auto *parent_val = current->get("__proto");
      if (!parent_val)
        parent_val = current->get("__class");
      if (!parent_val)
        parent_val = current->get("__struct");
      if (!parent_val)
        parent_val = current->get("__parent");
      if (parent_val && parent_val->isObjectId()) {
        current = heap_.object(parent_val->asObjectId());
      } else {
        current = nullptr;
      }
    }
    return hash;
  }
  Value objectGetWithClassChain(uint32_t obj_id, const std::string &key) {
    GCHeap::ObjectEntry *current_obj = heap_.object(obj_id);
    while (current_obj) {
      auto *val = current_obj->get(key);
      if (val)
        return *val;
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
    return Value::makeNull();
  }
  Value lookupGlobalByKey(const std::string &key) {
    auto it = globals.find(key);
    if (it != globals.end())
      return it->second;
    auto hostIt = host_function_globals_.find(key);
    if (hostIt != host_function_globals_.end())
      return hostIt->second;
    return Value::makeNull();
  }

  // Backedge loop detection
  void recordBackedgePublic(uint32_t ip) { recordBackedgeDeltaPublic(ip, 1); }
  // Batched form for JIT code: native loops report one call per
  // BACKEDGE_STRIDE taken backedges with the exact stride delta so
  // hotness, tier-up and profiler totals stay accurate at a fraction
  // of the call rate.
  void recordBackedgeDeltaPublic(uint32_t ip, uint32_t delta) {
    // Hot path: this runs on EVERY loop backedge (millions in the
    // benchmarks). Sub-threshold stays a counter bump plus two
    // relaxed atomics; everything else (frame lookup, per-function
    // profiler stat, hot-trace hook, tier-up, tier-2 site dedup)
    // only runs past the tier-1 threshold, and each one-shot event
    // only once per (function, ip) via the per-site cache - the old
    // shape re-hashed the function name and took hot_trace_mutex_
    // on EVERY past-threshold iteration, which dominated hot loops.
    auto &site = backedge_counters_[ip];
    const uint64_t count = (site.count += delta);
    trace_hot_count_.fetch_add(delta, std::memory_order_relaxed);
    profiler_.recordBackedgeTotal(delta);
    if (count < tier1_threshold_) {
      return;
    }
    if (!hasActiveFrames()) {
      return;
    }
    const auto &frame = currentFrame();
    if (!frame.function) {
      return;
    }
    const BytecodeFunction *fn = frame.function;
    if (frame.chunk) {
      profiler_.recordBackedge(frame.chunk->getFunctionIndex(fn), delta);
    }
    // (fn, ip) site key: computed lazily - the string hash is only
    // affordable on the one-shot event paths, never per iteration.
    auto site_key_of = [&fn, ip]() {
      return (static_cast<uint64_t>(std::hash<std::string>{}(fn->name)) << 32) ^ ip;
    };
    // Trace callback fires once per site past the tier-1 threshold
    // (hot-trace hooks; separate from function tier-up).
    // Tier-manager coherence: when the modern tiering pipeline is active
    // it owns every compile decision (thresholds, HAVEL_TIER1_ONLY
    // isolation, size caps, tier dedup, backend selection). The legacy
    // trace path compiles whole functions at O0 and marks them
    // jit_compiled without any of those gates, and TieredBackend::execute
    // prefers the optimizing tier, so a trace compile would silently
    // hijack execution away from working tier-1 code. Under --tiering the
    // callback stays off; tier-up happens exclusively through
    // maybeTierUp.
    if (site.trace_fn != fn && !(tiering_enabled_ && backend_)) {
      bool should_fire = false;
      {
        std::lock_guard<std::mutex> lock(hot_trace_mutex_);
        should_fire = hot_trace_sites_.insert(site_key_of()).second;
      }
      if (should_fire) {
        if (hot_trace_cb_) {
          hot_trace_cb_(*fn, ip, count);
        }
      }
      site.trace_fn = fn;
    }
    // Backedge-driven tier-up (TODO #25): loop-heavy functions tier on
    // backedge count even without binop feedback at the loop head.
    // maybeTierUp dedups by function name internally, so one attempt
    // per site is enough; a debugger suppresses without deciding, so
    // keep attempting while one is attached.
    if (site.tier1_fn != fn || debugger_attached_) {
      maybeTierUp(*fn, count, "backedge");
      if (!debugger_attached_) {
        site.tier1_fn = fn;
      }
    }
    // Tier-2 backedge hotness statistic: count each SITE once
    // (mirroring the site-key dedup above); actual tier-2 queueing is
    // the tier manager's job.
    if (count >= tier2_threshold_ && site.tier2_fn != fn) {
      bool first_time = false;
      {
        std::lock_guard<std::mutex> lock(hot_trace_mutex_);
        first_time = tier2_backedge_sites_.insert(site_key_of()).second;
      }
      if (first_time) {
        tier2_enqueue_count_.fetch_add(1, std::memory_order_relaxed);
      }
      site.tier2_fn = fn;
    }
  }

  // Direct invocation (bypasses stack, takes args as vector)
  Value invokeHostFunctionDirect(const std::string &name, const std::vector<Value> &args);

  VM();
  VM(const VMConfig &cfg);
  VM(const HostContext &ctx);
  VM(const HostContext &ctx, const VMConfig &cfg);
  ~VM() override;
  Value execute(const BytecodeChunk &chunk, const std::string &function_name,
                const std::vector<Value> &args = {}) override;
  // Execute persistently (preserves globals and heap - for REPL)
  Value executePersistent(const BytecodeChunk &chunk, const std::string &function_name,
                          const std::vector<Value> &args = {});

  // Evaluate a condition bytecode (for reactive watchers)
  // Executes condition code and returns result as boolean
  // Used by WatcherRegistry to re-evaluate conditions on variable changes
  // @param func_index The function index in bytecode (condition function)
  // @param ip Optional instruction pointer within function (default: 0)
  // @return Boolean result of condition evaluation
  bool evaluateConditionBytecode(uint32_t func_index, uint32_t ip = 0);

  Value evaluateExpressionBytecode(uint32_t func_index, size_t ip = 0);

  void registerSignal(const std::string &name, uint32_t func_id);
  void processSignalBindings(const std::string &changed_var);

  // Execute exactly one bytecode instruction in the current fiber
  // Returns immediately after one instruction (never blocks)
  // Used by main event loop for cooperative fiber scheduling
  // @param current_fiber The Fiber to execute in (must be RUNNABLE state)
  // @return VMExecutionResult indicating what happened
  VMExecutionResult executeOneStep(Fiber *current_fiber);

  // Load fiber's state into VM's global execution state
  // Must be called before executeOneStep() to restore suspended fiber
  // @param fiber The Fiber to load (must have SUSPENDED or pending state)
  void loadFiberState(Fiber *fiber);

  // Save VM's current execution state back to fiber
  // Must be called after executeOneStep() to persist execution progress
  // @param fiber The Fiber to save to (preserves IP for resumption)
  void saveFiberState(Fiber *fiber);

  // Initialize a newly-spawned goroutine for first execution
  // Sets up the initial call frame, resolves chunk from closure if needed,
  // and copies arguments into locals. If the function is JIT-compiled,
  // executes it via JIT directly and returns JITExecuted.
  // @param function_id Bytecode function index to execute
  // @param closure_id Closure context (0 for plain functions)
  // @param args Arguments to pass to the function
  // @param fallback_chunk Optional chunk to use when closure chunk is unavailable (e.g. after
  // reload)
  // @return GoroutineCallResult indicating success and execution mode
  enum class GoroutineCallResult { Failed, Interpreter, JITExecuted };

  // Primary entry: start a goroutine for first execution given a callable Value.
  // The Value already carries its chunk context (closure.chunk_ref) so the VM
  // can resolve everything internally. Caller does not need to know what kind
  // of callable it is.
  //
  // `out_result` receives the callable's return value when the whole call
  // completed in one go (the JIT path). It stays untouched otherwise, because
  // the interpreter path returns its value through the VM stack instead.
  GoroutineCallResult startGoroutineCall(const Value &callable, const std::vector<Value> &args,
                                         Value *out_result = nullptr);

  // Legacy entry with explicit (function_id, closure_id, fallback_chunk).
  // Bridges to startGoroutineCall(Value) by wrapping function_id into a
  // Value::makeFunctionObjId or using the closure_id directly. Prefer the
  // Value-based overload in new code.
  GoroutineCallResult startGoroutineCall(uint32_t function_id, uint32_t closure_id,
                                         const std::vector<Value> &args,
                                         const BytecodeChunk *fallback_chunk = nullptr);

  // Track which fiber is waiting on a specific thread
  // Called when a fiber is suspended waiting for THREAD_JOIN completion
  // @param thread_id The thread being waited on
  // @param fiber The fiber waiting (will be unparked when thread completes)
  void registerThreadWait(uint32_t thread_id, Fiber *fiber);

  // Get the fiber waiting on a specific thread (if any)
  Fiber *getThreadWaitingFiber(uint32_t thread_id) const;

  // Unregister a thread from tracking once the fiber is resumed
  void unregisterThreadWait(uint32_t thread_id);

  // Get all thread IDs that have waiting fibers (for iteration in main loop)
  // Thread-safe copy of all threads with suspended fibers
  std::vector<uint32_t> getWaitingThreadIds() const;

  // Check and clear all threads, calling callback for each waiting fiber
  // Callback signature: void(uint32_t thread_id, Fiber* waiting_fiber)
  // Used by ExecutionEngine to unpark fibers when threads complete
  template <typename Callback> void checkWaitingThreads(const Callback &on_fiber_ready) {
    std::shared_lock<std::shared_mutex> lock(thread_wait_mutex_);
    for (auto &[thread_id, fiber] : thread_wait_map_) {
      if (fiber) {
        on_fiber_ready(thread_id, fiber);
      }
    }
  }

  // ========== CALLER INFO ==========

  // ========== THREAD RESULTS (for await thread join) ==========
  // Get the result stored for a completed thread (used by ExecutionEngine to
  // populate wait_handle.resume_value when unparking a waiting goroutine)
  Value getThreadResult(uint32_t thread_id) const {
    auto it = thread_results_.find(thread_id);
    if (it != thread_results_.end())
      return it->second;
    return Value::makeNull();
  }

  // ========== CALLER INFO ==========
  // Returns caller info at given depth (0 = immediate caller, 1 = caller's caller, etc.)
  // Returns {function_name, line, file} as strings, or empty strings if unavailable
  struct CallerInfo {
    std::string function;
    uint32_t line = 0;
    uint32_t column = 0;
    std::string file;
  };
  CallerInfo getCallerInfo(int depth = 0) const;

  // Check if there are any active frames (for detecting completion)
  bool hasActiveFrames() const { return frame_count_ > 0; }

  Value call(const Value &callee_value, const std::vector<Value> &args = {});
  std::string toString(const Value &value);
  const std::string *getStringPtr(const Value &value) const;
  bool toBoolPublic(const Value &value);
  void setDebugMode(bool enabled) override;

  struct DebugFrameInfo {
    std::string function_name;
    std::string source_file;
    uint32_t line = 0;
    uint32_t column = 0;
    size_t frame_depth = 0;
  };

  struct DebugVarInfo {
    std::string name;
    std::string type;
    std::string value;
  };

  DebugStepMode debugStepMode() const { return debug_step_mode_; }
  void setDebugStepMode(DebugStepMode mode) { debug_step_mode_ = mode; }
  void setDebugStepFrameDepth(size_t depth) { debug_step_frame_depth_ = depth; }

  using DebugBreakCallback = std::function<void()>;
  void setDebugBreakCallback(DebugBreakCallback cb) { debug_break_cb_ = std::move(cb); }

  void setBreakpoint(const std::string &file, uint32_t line);
  void clearBreakpoint(const std::string &file, uint32_t line);
  void clearAllBreakpoints();
  bool hasBreakpoint(const std::string &file, uint32_t line) const;

  void setFunctionBreakpoint(const std::string &name) { debug_function_breakpoints_.insert(name); }
  void clearFunctionBreakpoint(const std::string &name) { debug_function_breakpoints_.erase(name); }
  void clearAllFunctionBreakpoints() { debug_function_breakpoints_.clear(); }
  bool hasFunctionBreakpoint(const std::string &name) const {
    return debug_function_breakpoints_.count(name) > 0;
  }

  void setBreakOnThrow(bool b) { debug_break_on_throw_ = b; }
  bool breakOnThrow() const { return debug_break_on_throw_; }
  void setBreakOnUncaught(bool b) { debug_break_on_uncaught_ = b; }
  bool breakOnUncaught() const { return debug_break_on_uncaught_; }

  Value currentExceptionValue() const { return current_exception_; }

  bool isPauseRequested() const { return debug_pause_requested_.load(); }
  void requestPause() { debug_pause_requested_.store(true); }

  std::vector<DebugFrameInfo> getStackFrames() const;
  DebugFrameInfo getCurrentFrameInfo() const;
  std::vector<DebugVarInfo> getLocals(int depth = -1);
  std::vector<DebugVarInfo> getDebugGlobals();
  Value evaluateInFrame(const std::string &expr, int depth = -1);

  bool checkDebugBreak();
  void attachDebugger();
  void detachDebugger();
  bool isDebuggerAttached() const { return debugger_attached_; }

  void registerHostFunction(const std::string &name, BytecodeHostFunction function) override;
  void registerHostFunction(const std::string &name, size_t arity, BytecodeHostFunction function);
  void unregisterHostFunction(const std::string &name);
  bool hasHostFunction(const std::string &name) const override;

  // Spawn a new goroutine (fiber) to execute a closure or function concurrently
  // @param callee The closure or function object to execute
  // @param args Arguments to pass to the function
  // @return Goroutine ID
  uint32_t spawnGoroutine(const Value &callee, const std::vector<Value> &args = {});

  // Close open upvalue cells captured by a closure being spawned as a
  // goroutine. Open cells index the spawning frame's locals; the goroutine's
  // own locals layout makes those indices invalid, so capture the values.
  void closeOpenUpvaluesForSpawn(uint32_t closure_id);

  // Spawn a goroutine from a registered callback
  uint32_t spawnCallback(CallbackId id, const std::vector<Value> &args = {});

  // Spawn a goroutine from a registered callback with explicit priority
  uint32_t spawnCallback(CallbackId id, FiberPriority priority,
                         const std::vector<Value> &args = {});

  // Create a persistent goroutine for a hotkey callback.
  // Unlike spawnCallback, this goroutine:
  //   - Is immediately parked (Suspended) after creation
  //   - Is recycled on each trigger via Scheduler::requeueFront()
  //   - Never transitions to Done (re-suspends in handleReturned)
  // This eliminates per-press goroutine allocation for hotkeys.
  uint32_t createPersistentHotkeyCallback(CallbackId id, FiberPriority priority,
                                          const std::vector<Value> &args = {},
                                          HotkeyPolicy policy = HotkeyPolicy(0),
                                          const std::string &alias = "");

  // Build a direct-call thunk for a hotkey callback.
  // Analyzes the callback's bytecode; if it's host-only (only calls host
  // functions with pre-resolvable arguments), returns a thunk that invokes
  // the host functions directly, bypassing VM dispatch entirely.
  DirectCallThunk buildDirectCallThunk(CallbackId id);

  // Retrieve a stored thunk by callback ID (empty if none).
  DirectCallThunk getDirectCallThunk(CallbackId id) const {
    auto it = direct_call_thunks_.find(id);
    if (it != direct_call_thunks_.end())
      return it->second;
    return {};
  }
  void storeDirectCallThunk(CallbackId id, DirectCallThunk thunk) {
    direct_call_thunks_[id] = std::move(thunk);
  }

  // Execute a DirectCallThunk: calls each host function directly without
  // VM dispatch. Returns true if all calls succeeded.
  bool executeDirectCallThunk(const DirectCallThunk &thunk);

  void garbageCollectionSafePoint(size_t work_budget = 0);

  void requestSuspension(uint8_t reason, void *context = nullptr) {
    if (std::getenv("HAVEL_TRACE_SLEEP")) {
      // fprintf(stderr, "[SLEEPDBG] requestSuspension reason=%d inline=%d exec_fiber=%d last=%d\n",
      // (int)reason, (int)inline_yield_active_, (int)(current_executing_fiber_!=nullptr),
      // (int)last_suspension_reason_);
    }
    suspension_requested_ = true;
    suspension_reason_ = reason;
    suspension_context_ = context;
  }
  bool isSuspensionRequested() const { return suspension_requested_; }
  void clearSuspensionRequest() { suspension_requested_ = false; }

  // Check if VM is currently executing a fiber (for goroutine context detection)
  bool hasCurrentExecutingFiber() const { return current_executing_fiber_ != nullptr; }

  // JIT yield-point: scheduler calls this to request preemption of
  // a long-running JIT-compiled function. The JIT's havel_vm_check_yield()
  // stub reads this flag and throws JitCoroutineSignal if set.
  void requestJitYield() { jit_yield_requested_.store(true, std::memory_order_release); }
  bool consumeJitYieldRequest() {
    return jit_yield_requested_.exchange(false, std::memory_order_acq_rel);
  }
  void setYieldCallback(std::function<void()> cb) { yield_callback_ = std::move(cb); }
  void registerShutdownCallback(std::function<void()> cb) {
    if (cb) shutdown_callbacks_.push_back(std::move(cb));
  }
  bool hasYieldCallback() const { return static_cast<bool>(yield_callback_); }
  void setHotTraceCallback(HotTraceCallback cb) { hot_trace_cb_ = std::move(cb); }
  bool hasHotTraceCallback() const { return static_cast<bool>(hot_trace_cb_); }
  uint8_t getSuspensionReason() const { return suspension_reason_; }
  void *getSuspensionContext() const { return suspension_context_; }

  uint8_t getLastSuspensionReason() const { return last_suspension_reason_; }
  void *getLastSuspensionContext() const { return last_suspension_context_; }
  void clearLastSuspension() {
    last_suspension_reason_ = 0;
    last_suspension_context_ = nullptr;
  }
  void setLastSuspension(uint8_t reason, void *ctx) {
    last_suspension_reason_ = reason;
    last_suspension_context_ = ctx;
  }
  bool isInlineYieldActive() const { return inline_yield_active_; }

  // Register a suspended fiber waiting on a channel receive
  void registerChannelWait(uint32_t channel_id, Fiber *fiber);
  // Resume a suspended fiber waiting on a channel receive
  Fiber *resumeChannelWait(uint32_t channel_id);

  uint32_t getHostFunctionIndex(const std::string &name);
  void throwError(const std::string &msg);

  using HotFunctionCallback = std::function<void(const BytecodeFunction &)>;
  void setHotFunctionCallback(HotFunctionCallback cb) { hot_func_cb_ = std::move(cb); }

  // Runtime profiling (TODO #26): aggregate counters, safe to read from any
  // thread; summary() is for diagnostics only (hvdb status, shutdown report).
  const RuntimeProfiler &profiler() const { return profiler_; }
  RuntimeProfiler &profiler() { return profiler_; }

  // ===== Tier manager (TODO #25) =====
  //
  // Central tier-up decision, shared by every trigger site (per-IP binop
  // feedback, backedge hotness, function invocation). The decision weighs
  // the profiler's evidence against the thresholds and the function's size:
  //
  //   tier 1 (fast JIT):  hotness >= tier1_threshold_ AND
  //                       size <= tier1_max_instructions_
  //   tier 2 (optimizing): hotness >= tier2_threshold_ AND
  //                       size <= tier2_max_instructions_
  //
  // where hotness is the strongest available signal at the call site
  // (binop feedback count, backedge count, or invocation count). Every
  // function is decided once per tier; the sets below dedup.
  void maybeTierUp(const BytecodeFunction &func, uint64_t hotness, const char *reason) {
    if (!tiering_enabled_ || !backend_ || debugger_attached_) {
      return;
    }
    // Module-function tiering: LIFTED (previously gated behind
    // HAVEL_TIER1_MODULES). The gate existed because the JIT execute path
    // pushed no interpreter frame, so a compiled module function's
    // Runtime-ABI global writes persisted against the CALLER's frame
    // (closure_id 0 when called from __main__), never reaching the
    // module's sidecar - module-level caches then diverged depending on
    // which path touched them last (the self-hosted parser's BP_TABLE
    // broke exactly this way). Both prerequisites the gate's lift
    // demanded are now in place: doCall's JIT branch performs the
    // module-globals snapshot swap for ClosureId calls AND establishes
    // the callee's frame context (synthetic CallFrame with
    // closure_id/chunk, globals sidecar swap, current_chunk swap - see
    // VM.cpp doCall jit path), passing a correctness sweep (16 real smoke
    // tests, full --lint parse+typecheck+emit, an 80-fn
    // parse-verification script with tier1=5 parser functions compiled).
    // The BP_TABLE-divergence class the old comment demanded a regression
    // test for is covered by scripts/smoke/test_issue_mod_lazy_cache_tiering.hv
    // (drives module functions past tier-up, asserts the module cache is
    // built exactly once and correct through the tiered path; slow-tier,
    // so the full pre-merge gate runs it). Coroutine/suspension opcodes
    // in tiered module functions route through the JitCoroutineSignal
    // fallback. HAVEL_TIERING=0 remains the global opt-out.
    const size_t size = func.instructions.size();
    if (size == 0 || size > tier1_max_instructions_) {
      return; // never worth compiling (empty or above the tier-1 cap)
    }
    if (hotness < tier1_threshold_) {
      return;
    }
    // Captured-locals refusal: a local captured by an inner closure lives in
    // a born-closed box cell (the authoritative storage); the flat slot only
    // holds a stale copy. Compiled code writes flat slots directly, so a
    // tiered function with captured locals would diverge from its boxes.
    // Refusal is derived at runtime from actual CLOSURE captures - there is
    // no compiler-side list to keep in sync (functions_with_captured_locals_).
    if (functionCapturesLocals(&func)) {
      tier1_refused_count_.fetch_add(1);
      ::havel::debug("[tiering] {} tier-1 refused: function has captured locals "
                     "(box coherence); interpreter fallback",
                     func.name);
      return;
    }
    const std::string key = func.name;
    // Debug isolation: HAVEL_TIER1_ONLY=<name[,name...]> restricts tier-up
    // to the listed functions (miscompile bisects; not a production knob).
    static const std::string only_env =
        std::getenv("HAVEL_TIER1_ONLY") ? std::getenv("HAVEL_TIER1_ONLY") : std::string();
    if (!only_env.empty()) {
      bool listed = false;
      size_t pos = 0;
      while (pos <= only_env.size() && !listed) {
        size_t comma = only_env.find(',', pos);
        const std::string tok =
            only_env.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (tok == key)
          listed = true;
        if (comma == std::string::npos)
          break;
        pos = comma + 1;
      }
      if (!listed)
        return;
    }
    if (!tier1_compiled_.count(key)) {
      tier1_compiled_.insert(key);
      // HAVEL_TIER1_DUMP=1: dump the exact bytecode handed to the tier-1
      // backend (opcode stream, constants, upvalues, defaults) so lowering
      // audits can replay the input offline. Diagnostic knob; env-gated so
      // bisect runs keep argv byte-identical.
      if (std::getenv("HAVEL_TIER1_DUMP")) {
        std::fprintf(stderr, "[tier1-dump] fn %s params=%u locals=%u variadic=%u\n",
                     func.name.c_str(), func.param_count, func.local_count,
                     func.variadic_param_index == UINT32_MAX ? 0u : 1u);
        for (size_t di = 0; di < func.instructions.size(); ++di) {
          const auto &dinst = func.instructions[di];
          std::fprintf(stderr, "[tier1-dump] %s %zu: op=%u", func.name.c_str(), di,
                       static_cast<unsigned>(dinst.opcode));
          for (const auto &dop : dinst.operands) {
            std::fprintf(stderr, " %s", dop.toString().c_str());
          }
          std::fprintf(stderr, "\n");
        }
        for (size_t ci = 0; ci < func.constants.size(); ++ci) {
          std::fprintf(stderr, "[tier1-dump] %s const[%zu] = %s\n", func.name.c_str(), ci,
                       func.constants[ci].toString().c_str());
        }
        for (size_t ui = 0; ui < func.upvalues.size(); ++ui) {
          std::fprintf(stderr, "[tier1-dump] %s upval[%zu] index=%u captures_local=%d\n",
                       func.name.c_str(), ui, func.upvalues[ui].index,
                       func.upvalues[ui].captures_local ? 1 : 0);
        }
      }
      if (backend_->compile_tier(func, 1)) {
        tier1_transition_count_.fetch_add(1);
        profiler_.recordTier1Compile(key);
        ::havel::debug("[tiering] {} -> tier1 ({}, hotness={})", key, reason, hotness);
        // The execute fast paths gate on jit_compiled for ANY backend, not
        // just the legacy ORC flag: mark the function so calls route through
        // the backend's compiled code.
        func.jit_compiled = true;
      } else {
        // The backend refused (opcodes outside the vetted lowering subset,
        // or a genuine compile failure). The function keeps the interpreter
        // fallback - counted and reported so refusals are never silent.
        tier1_refused_count_.fetch_add(1);
        ::havel::debug("[tiering] {} tier-1 compile refused ({}); interpreter fallback", key,
                       reason);
      }
    }

    // Tier 2 queueing: only small, very hot functions qualify. Re-checked
    // on every hot event and deduped by its own sets. Previously this sat
    // INSIDE the one-shot tier-1 guard above, so a function could only
    // ever queue if its FIRST tier-up moment had already crossed
    // tier2_threshold - the steady-state tier-2 path was dead wiring
    // (tier2_enqueued counted backedge-site statistics only; a
    // 20k-invocation bench queued two functions by crossing both
    // thresholds at once, a 3k one queued none).
    if (hotness >= tier2_threshold_ && size <= tier2_max_instructions_ &&
        !tier2_compiled_.count(key)) {
      tier2_compiled_.insert(key);
      {
        std::lock_guard<std::mutex> lk(tier2_queue_mutex_);
        if (tier2_queued_or_compiling_.insert(key).second) {
          tier2_queue_.push(func);
          tier2_enqueue_count_.fetch_add(1);
          ::havel::debug("[tiering] {} queued for tier2", key);
        } else {
          tier2_skip_duplicate_count_.fetch_add(1);
        }
      }
    }
  }

  // Spawn the background tier-2 compiler thread once; the worker drains the
  // queue until shutdown marks it stopped and the queue is empty.
  //
  // RETIRED: the worker compiled into the shared ORC LLJIT session while the
  // VM thread executed previously compiled code - concurrent module
  // definition/finalization against live execution corrupted calls
  // (self-hosted parser broke exactly when tier-2 promotions landed, at any
  // optimization level, with the lookup tables already mutex-guarded).
  // Tier-2 compiles now drain on the VM thread at dispatch checkpoints
  // (drainPendingTier2Compiles) - compilation and execution never overlap by
  // construction, and the gc-suspend gate keeps drains out of JIT-called
  // frames. The shutdown flush in ~VM drains the tail synchronously.
  void ensureTier2Worker() {
    // No-op: kept for source compatibility with the retired worker-thread
    // design; tier-2 work drains on the VM thread instead.
  }

  // Compile up to max_compiles queued tier-2 functions on the calling (VM)
  // thread. Call ONLY from dispatch checkpoints with no JIT frame live: the
  // gc_suspend_counter_ gate enforces that (havel_vm_call holds a defer
  // guard for the whole JIT-called re-entry). Bounded by max_compiles so a
  // hot parse pays at most one background-grade compile per checkpoint.
  void drainPendingTier2Compiles(uint32_t max_compiles) {
    if (!backend_ || max_compiles == 0) {
      return;
    }
    // Debug isolation: HAVEL_TIER2_MAX=<n> caps total tier-2 compiles per
    // run (miscompile bisects; not a production knob).
    static const uint64_t tier2_max = []() -> uint64_t {
      if (const char *env = std::getenv("HAVEL_TIER2_MAX")) {
        try {
          return std::stoull(env);
        } catch (...) {
        }
      }
      return UINT64_MAX;
    }();
    for (uint32_t done = 0; done < max_compiles; ++done) {
      if (tier2_compile_count_.load() >= tier2_max) {
        return;
      }
      std::optional<BytecodeFunction> fn;
      {
        std::lock_guard<std::mutex> lk(tier2_queue_mutex_);
        if (tier2_queue_.empty()) {
          return;
        }
        fn = tier2_queue_.front();
        tier2_queue_.pop();
      }
      backend_->compile_tier(*fn, 2);
      tier2_compile_count_.fetch_add(1);
      profiler_.recordTier2Compile(fn->name);
      ::havel::debug("[tiering] {} -> tier2", fn->name);
      std::lock_guard<std::mutex> lk(tier2_queue_mutex_);
      tier2_queued_or_compiling_.erase(fn->name);
    }
  }

  // Drain the queued tier-2 compiles, bounded by PROGRESS rather than by
  // queue emptiness alone. No-op unless the shutdown-flush flag is set
  // (HAVEL_TIER2_FLUSH=1 / cfg.tier2_flush_on_shutdown).
  //
  // An embedder MUST call this from its shutdown path while the JIT is still
  // attached. ~VM() alone cannot do the job: Launcher/engine shutdown calls
  // setJITCompiler(nullptr) before vm_.reset(), so by the time ~VM runs,
  // backend_ is null, drainPendingTier2Compiles returns at its !backend_
  // guard, and the queue that a whole run spent filling is dropped
  // uncompiled. HavelEngine::shutdown() calls this.
  //
  // Progress matters for the same reason: drainPendingTier2Compiles returns
  // WITHOUT draining when no further compile is allowed (HAVEL_TIER2_MAX
  // reached, no backend). Looping on a queue nothing can ever serve spun at
  // 100% CPU until the watchdog killed the process (measured: user == real,
  // sys ~0.07s over 40s, with HAVEL_TIER2_MAX=0 so no compile was even
  // attempted). One pass that compiled nothing means stop.
  void flushTier2Queue() {
    if (!tier2_flush_on_shutdown_) {
      return;
    }
    while (!tier2QueueEmpty()) {
      const uint64_t compiled_before = tier2_compile_count_.load();
      size_t remaining = 0;
      {
        std::lock_guard<std::mutex> lk(tier2_queue_mutex_);
        remaining = tier2_queue_.size();
      }
      uint32_t batch = remaining > 32 ? 32 : static_cast<uint32_t>(remaining);
      drainPendingTier2Compiles(batch);
      if (tier2_compile_count_.load() == compiled_before)
        break; // no progress possible - the queue can never drain further
    }
  }

  bool tier2QueueEmpty() {
    std::lock_guard<std::mutex> lk(tier2_queue_mutex_);
    return tier2_queue_.empty();
  }

  // Backend attachment (TODO #18/#19): the VM executes through a
  // CompilerBackend. The interpreter is always available as the reference
  // path; a JIT backend replaces the fast path when attached.
  void setBackend(std::unique_ptr<CompilerBackend> backend) { backend_ = std::move(backend); }
  CompilerBackend *getBackend() const { return backend_.get(); }

  // Legacy attachment shim: wraps a JITCompiler in the backend boundary.
  // New embedders should build a JITCompilerBackend (owning) and call
  // setBackend; this keeps Havel.cpp/HavelEngine wiring compiling while
  // those migrate.
  void setJITCompiler(std::unique_ptr<JITCompiler> jit) {
    if (jit) {
      backend_ = std::make_unique<JITCompilerBackend>(std::move(jit));
    } else {
      backend_.reset();
    }
  }
  // Diagnostic accessors for embedders that still report on the legacy
  // interface (hvdb status output, launcher JIT flag wiring). Null when no
  // JIT is attached. Sees through the TieredBackend composite to its
  // optimizing (ORC) tier.
  JITCompiler *getJITCompiler() const {
    if (auto *jit_backend = dynamic_cast<JITCompilerBackend *>(backend_.get())) {
      return jit_backend->legacy();
    }
    if (auto *tiered = dynamic_cast<TieredBackend *>(backend_.get())) {
      auto *optimizing = tiered->optimizing();
      if (auto *jit_backend = dynamic_cast<JITCompilerBackend *>(optimizing)) {
        return jit_backend->legacy();
      }
    }
    return nullptr;
  }

  // System object initializer - called after registerDefaultHostGlobals()
  void setSystemObjectInitializer(SystemObjectInitializer init) {
    system_object_initializer_ = std::move(init);
  }

  void setMaxCallDepth(size_t value);
  void setProfilingEnabled(bool enabled) { profiling_enabled_ = enabled; }
  void setTraceExecution(bool enabled) { trace_execution_ = enabled; }
  void setTraceGC(bool enabled) { trace_gc_ = enabled; }
  void setTraceScheduler(bool enabled) { trace_scheduler_ = enabled; }
  void setTraceCalls(bool enabled) { trace_calls_ = enabled; }
  void setTraceGlobals(bool enabled) { trace_globals_ = enabled; }
  void setTraceChannels(bool enabled) { trace_channels_ = enabled; }
  void setTraceHotkeys(bool enabled) { trace_hotkeys_ = enabled; }
  void setTraceWhen(bool enabled) { trace_when_ = enabled; }
  void setTraceAsync(bool enabled) { trace_async_ = enabled; }
  bool isTraceExecution() const { return trace_execution_; }
  bool isTraceGC() const { return trace_gc_; }
  bool isTraceScheduler() const { return trace_scheduler_; }
  bool isTraceCalls() const { return trace_calls_; }
  bool isTraceGlobals() const { return trace_globals_; }
  bool isTraceChannels() const { return trace_channels_; }
  bool isTraceHotkeys() const { return trace_hotkeys_; }
  bool isTraceWhen() const { return trace_when_; }
  bool isTraceAsync() const { return trace_async_; }

  // Instruction tracing for --trace flag
  void traceInstruction(const Instruction &inst, const BytecodeFunction *func, size_t frame_depth,
                        size_t ip) const;
  void traceGC(const std::string &message) const;
  void traceScheduler(const std::string &message) const;
  void traceCall(const std::string &message) const;
  void traceGlobal(const std::string &message) const;
  void traceChannel(const std::string &message) const;
  void traceHotkey(const std::string &message) const;
  void traceWhen(const std::string &message) const;
  void traceAsync(const std::string &message) const;
  uint64_t executedInstructionCount() const { return executed_instructions_; }
  void setMaxInstructions(uint64_t limit) {
    max_instructions_ = limit;
    // The budget bounds the VM's TOTAL work, so setting a new limit starts
    // a fresh count. Resetting here (rather than in execute()) keeps the
    // bound meaningful for code that runs through more than one
    // execute() call - eval(), a module load, a re-entrant host call -
    // each of which would otherwise clear the count and let an unbounded
    // loop escape the budget.
    executed_instructions_ = 0;
    fast_path_limit_counter_ = 0;
  }
  uint64_t maxInstructions() const { return max_instructions_; }
  uint64_t opcodeCount(OpCode opcode) const { return opcode_counts_[static_cast<uint8_t>(opcode)]; }

  // Enforce the instruction limit from the fast dispatch path. Called at the
  // fast path's periodic checkpoint with the shared dispatch counter's
  // current value.
  //
  // The dispatch counter (dispatch_instr_counter_) is reset by beginFastTick
  // at every scheduler tick, so it alone cannot measure a script's total
  // work. The tracker fast_path_limit_counter_ is tick-local too: it holds
  // the dispatch counter's value at the last checkpoint of THIS tick, so
  // the delta is exactly the instructions run since that checkpoint. The
  // tick's tail (the instructions after the last checkpoint) is accounted
  // by endFastTick, so every instruction is counted exactly once.
  //
  // The cumulative count lands in executed_instructions_, the same counter
  // the slow path uses: a script may run both paths (the fast path redirects
  // to the slow path for complex opcodes), so separate counters would let
  // the total work reach twice the configured budget.
  void checkFastPathInstructionLimit(uint64_t dispatch_counter_now) {
    const uint64_t delta = dispatch_counter_now >= fast_path_limit_counter_
                               ? dispatch_counter_now - fast_path_limit_counter_
                               : dispatch_counter_now; // counter was reset since the last check
    fast_path_limit_counter_ = dispatch_counter_now;
    executed_instructions_ += delta;
    if (executed_instructions_ > max_instructions_) {
      throw std::runtime_error("VM instruction limit exceeded (" +
                               std::to_string(max_instructions_) + ") - possible infinite loop");
    }
  }

  void setHeadlessMode(bool enabled) { headlessMode_ = enabled; }
  bool isHeadlessMode() const { return headlessMode_; }

  void setSelfHostedModulesPath(const std::string &path) { self_hosted_modules_path_ = path; }
  const std::string &getSelfHostedModulesPath() const { return self_hosted_modules_path_; }

  void setGcAllocationBudget(size_t value) { heap_.setAllocationBudget(value); }
  void runGarbageCollection() { collectGarbage(); }
  GCHeap::Stats gcStats() const { return heap_.stats(); }
  GCHeap &getHeap() { return heap_; }
  const GCHeap &getHeap() const { return heap_; }
  const VMConfig &vmConfig() const { return vm_config_; }
  uint64_t getMemoryUsage() const { return heap_.approxHeapBytes(); }
  uint64_t getHeapMaxBytes() const { return heap_.heapMaxBytes(); }

  // Own a pinned root for the VM's lifetime.
  //
  // pinExternalRoot() returns an id the caller must keep to release it. Several
  // call sites dropped the id on the floor - notably InputBridge's hotkey
  // registration - which pinned one root per hotkey binding that no shutdown
  // path could ever release. This records the id so the existing shutdown loop
  // can release it alongside host_function_gc_roots_.
  void trackExternalRoot(uint64_t root_id);

  void setEventQueue(class EventQueue *eq);
  class EventQueue *getEventQueue() { return event_queue_; }
  void processPendingEvents();
  void processEventsAndYield();

  void setWatcherRegistry(WatcherRegistry *wr) { watcher_registry_ = wr; }
  WatcherRegistry *getWatcherRegistry() const { return watcher_registry_; }

  void setScheduler(Scheduler *sched) { scheduler_ = sched; }
  Scheduler *getScheduler() const { return scheduler_; }

  std::function<void(const std::string &)> on_var_changed_sync_;
  std::atomic<bool> on_var_changed_busy_{false};

  void setOnVarChangedSync(std::function<void(const std::string &)> cb) {
    on_var_changed_sync_ = std::move(cb);
  }

  // Non-zero while deepWrapModuleFunctions is on the stack. The
  // conditional-hotkey re-eval path uses this to decide between
  // synchronous (cond function runs immediately, sees the just-stored
  // global) and deferred (queued to pending_var_changes_ for drain at
  // the next scheduler tick) emission. Synchronous re-eval from inside
  // deepWrapModuleFunctions crosses the still-being-wrapped module FFI
  // and wedges the frame; deferral is mandatory in that case.
  std::atomic<int> deep_wrap_module_functions_depth_{0};

  // Track nested module wrapper executions to prevent stack overflow
  // from deeply nested dispatch loops. Each wrapped module function
  // runs runDispatchLoop, which can call other wrapped functions.
  std::atomic<int> module_wrapper_execution_depth_{0};
  static constexpr int MAX_MODULE_WRAPPER_EXECUTION_DEPTH = 50;

  // >0 while a wrapped module function's dispatch loop is on the C++
  // stack. Re-entrant scheduling (e.g. processGoroutinesInline from a
  // yieldNow inside a module fn) must not run sibling goroutines in
  // this window: ambient globals is the module's map, so siblings
  // would resolve their script globals against the wrong scope.
  int moduleWrapperDepth() const {
    return module_wrapper_execution_depth_.load(std::memory_order_acquire);
  }

  // Drain callback invoked by host-side getters that read state derived
  // from conditional-hotkey re-eval (e.g. Hotkey.grab). HavelEngine
  // sets this to its drainPendingVarChanges(): if the caller just
  // performed a STORE_GLOBAL that queued a var change, this flushes the
  // pending re-eval before the getter reads ctx->grab. Otherwise
  // scripts that do `mode = "gaming"; ...; hotkey.grab` inside the
  // same goroutine tick see stale grab state.
  std::function<void()> drain_conditional_hotkey_pending_fn_;
  void setDrainConditionalHotkeyPendingFn(std::function<void()> cb) {
    drain_conditional_hotkey_pending_fn_ = std::move(cb);
  }
  void drainConditionalHotkeyPending() {
    if (drain_conditional_hotkey_pending_fn_)
      drain_conditional_hotkey_pending_fn_();
  }

  // When true, the script requested program exit (via exit() host function)
  std::atomic<bool> exit_requested_{false};
  bool exitRequested() const { return exit_requested_.load(); }
  // The exit code passed to the exit() function
  std::atomic<int> exit_code_{0};
  int exitCode() const { return exit_code_.load(); }
  // Cooperative exit request, shared by the exit()/sys.exit host fns
  // (VMHostFunctions) and stdlib modules (SysModule's sys.exit): sets the
  // flag + code so the engine's loops shut down cleanly instead of
  // calling std::exit mid-goroutine.
  void requestExit(int code) {
    exit_code_.store(code);
    exit_requested_.store(true);
  }

  void setGlobal(std::string name, Value value) {
    assertVMThread("setGlobal");
    auto key = name;
    globals[std::move(name)] = std::move(value);
    emitVariableChanged(key);
    // A module publishes its namespace with setGlobal(name, obj) while a
    // HostModuleScope is active. Mark the object so an unknown member on
    // it raises instead of resolving to null. The depth counter keeps the
    // VM's own globals (published outside any module scope) out of the
    // namespace set.
    if (host_module_scope_depth_ > 0 && globals[key].isObjectId())
      module_namespace_names_.insert(key);
  }

  // Marks an object as a module namespace. The marker lives on the VM, not
  // on the object, so it never shows up in object.keys().
  //
  // A module namespace has a closed member set: every function and
  // constant it publishes is a field of the namespace object. A name that
  // is not among them is a typo or a removed API, so an unknown member
  // access raises instead of silently resolving to null.
  void markModuleNamespace(const Value &value);

  // Publishes a module namespace under a global name and marks it.
  // Bridges and stdlib modules use this instead of a bare setGlobal, so
  // the namespace is recognised without maintaining a list of names.
  void setModuleNamespace(std::string name, Value value) {
    setGlobal(name, value);
    if (globals[name].isObjectId())
      module_namespace_names_.insert(name);
  }

  // True when the value is an object published as a module namespace.
  bool isModuleNamespace(const Value &value) const;
  // Name of the module namespace this value is published under, or "" when
  // the value is not a namespace. Same lookup chain as isModuleNamespace.
  std::string moduleNamespaceName(const Value &value) const;

  // Module-globals persistence for the Runtime ABI global_set bridge
  // (CoreRuntimeExports): the interpreter's STORE_GLOBAL, when running in
  // a module function frame (closure_id != 0), also persists the write to
  // the closure's shared module_globals map and records the key in the
  // frame's written_globals list so doReturn refreshes the caller's
  // snapshot (VMDispatch.cpp STORE_GLOBAL). JIT-compiled code takes this
  // path too, or module-level caches (BP_TABLE and friends) written by
  // compiled functions would be lost for every other frame - the exact
  // corruption that broke the self-hosted parser when the launcher's
  // getBPTABLE tiered up.
  // Global read for the Runtime ABI global_get bridge: the interpreter's
  // LOAD_GLOBAL chain is globals -> lazy modules -> host functions ->
  // closure module_globals sidecar. JIT code reads through this seam so
  // module-level state written by any frame (sidecar) is visible.
  // Returns true with *out set; false = genuinely undefined (caller
  // decides null vs error).
  // Runtime-ABI seam (JitRuntimeBridges eq/neq): the interpreter's EQ
  // compares strings by CONTENT across representations (heap StringId,
  // chunk-local StringValId, RegexValId - see valuesEqualDeep); the
  // bridges' raw-bit NaN dance cannot, so JIT-compiled code comparing a
  // heap string against a chunk-local string constant (the self-hosted
  // emitter's node.kind vs "NumberLiteral") always saw "not equal" and
  // every dispatch fell through to the null branch. This seam gives the
  // bridges the interpreter's exact string-equality behavior.
  bool stringsEqualPublic(uint64_t l_bits, uint64_t r_bits) const {
    Value l = Value::fromRawBits(l_bits);
    Value r = Value::fromRawBits(r_bits);
    auto ls = valueAsString(l);
    if (!ls)
      return false;
    auto rs = valueAsString(r);
    return rs.has_value() && *ls == *rs;
  }

  // Runtime-ABI seam (JitRuntimeBridges lt/lte/gt/gte): the interpreter
  // orders string operands lexicographically (VMArithmetic's string path
  // resolves both sides and does a std::string compare); the pure word
  // bridges coerce to double, so a string ordering comparison in JIT'd
  // code became NaN-vs-NaN and always read false. json.hv's parseNumber
  // died on exactly that: `_isDigit` guards with `ch >= "0"`, the tiered
  // callee answered false, the digit loop never ran, and parse returned
  // null (test_json_stringify under HAVEL_TIERING). Returns -1/0/1;
  // callers only reach this when both operands are string-ish.
  int stringComparePublic(uint64_t l_bits, uint64_t r_bits) const {
    Value l = Value::fromRawBits(l_bits);
    Value r = Value::fromRawBits(r_bits);
    auto ls = valueAsString(l);
    auto rs = valueAsString(r);
    if (!ls || !rs)
      return 0;
    if (*ls < *rs)
      return -1;
    if (*ls > *rs)
      return 1;
    return 0;
  }

  bool resolveGlobalPublic(const std::string &name, Value *out) {
    auto it = globals.find(name);
    if (it != globals.end()) {
      *out = it->second;
      return true;
    }
    auto hostIt = host_function_globals_.find(name);
    if (hostIt != host_function_globals_.end()) {
      *out = hostIt->second;
      return true;
    }
    const auto &cf = currentFrame();
    if (cf.closure_id != 0) {
      auto *closure = heap_.closure(cf.closure_id);
      auto closure_mg = closureModuleGlobals(closure);
      if (closure_mg) {
        auto sideIt = closure_mg->find(name);
        if (sideIt != closure_mg->end()) {
          *out = sideIt->second;
          return true;
        }
      }
    }
    // Module base layer (see baseModuleGlobals_): namespace objects
    // (fs, sys, ...) visible from every module context without
    // per-module seeding. AFTER the sidecar step: a module's own value
    // for a shared name must win over the engine-wide base object.
    // Same order as the interpreter's LOAD_GLOBAL arm so JIT and
    // interpreter resolve identically.
    if (baseModuleGlobals_) {
      auto baseIt = baseModuleGlobals_->find(name);
      if (baseIt != baseModuleGlobals_->end()) {
        *out = baseIt->second;
        return true;
      }
    }
    return false;
  }

  // Layer probes for the [gg] global-read diagnostic (CoreRuntimeExports):
  // report which resolution layer a compiled-code global read hits, so a
  // context-dependent miss can be attributed (ambient swap vs sidecar
  // absence vs true undefined). Order mirrors resolveGlobalPublic.
  bool ambientHasGlobalPublic(const std::string &name) const {
    return globals.find(name) != globals.end();
  }
  bool hostFunctionTableHasPublic(const std::string &name) const {
    return host_function_globals_.find(name) != host_function_globals_.end();
  }
  bool frameSidecarHasGlobalPublic(const std::string &name) const {
    const auto &cf = currentFrame();
    if (cf.closure_id == 0)
      return false;
    auto *closure = heap_.closure(cf.closure_id);
    return closure && closure->module_globals &&
           closure->module_globals->find(name) != closure->module_globals->end();
  }
  bool baseModuleGlobalsHasPublic(const std::string &name) const {
    return baseModuleGlobals_ && baseModuleGlobals_->find(name) != baseModuleGlobals_->end();
  }

  // True when `obj_id` names a namespace-style object: one reachable as
  // a global — the ambient, the shared module base, or a pushed globals
  // frame. CALL_METHOD (interpreter and the havel_vm_call_method bridge)
  // uses this to classify a receiver as a module/namespace object (no
  // implicit self argument) vs a plain instance object. The old inline
  // scans walked only the ambient map: O(entries) per method call, and
  // since module maps stopped being seeded with the stdlib the ambient
  // alone no longer contains the namespace objects. The ambient "this"
  // self-binding never classifies (class-instance methods store the
  // receiver there — see havel_vm_call_method).
bool isNamespaceObjectGlobal(uint32_t obj_id) const {
    for (const auto &g : globals) {
      if (g.first == "this")
        continue;
      if (g.second.isObjectId() && g.second.asObjectId() == obj_id)
        return true;
    }
    if (baseModuleGlobals_) {
      for (const auto &g : *baseModuleGlobals_) {
        if (g.first == "this")
          continue;
        if (g.second.isObjectId() && g.second.asObjectId() == obj_id)
          return true;
      }
    }
    for (const auto &frame : globals_stack_) {
      for (const auto &g : frame.first) {
        if (g.first == "this")
          continue;
        if (g.second.isObjectId() && g.second.asObjectId() == obj_id)
          return true;
      }
    }
    return false;
  }

  // Find the object bound to `name` across every map a global read can
  // reach: the ambient, the shared module base, then the pushed
  // globals_stack_ frames (innermost first, matching LOAD_GLOBAL's read
  // order). Used by the module loader's circular-dependency escape
  // hatch, which previously consulted only the ambient — during a nested
  // module load the ambient is the loading module's sandbox, which no
  // longer carries the stdlib namespace objects (see VM::loadModule).
  // Returns false when the name is not bound in any of them.
  bool findGlobalValueByName(const std::string &name, Value *out) const {
    auto it = globals.find(name);
    if (it != globals.end()) {
      *out = it->second;
      return true;
    }
    if (baseModuleGlobals_) {
      auto baseIt = baseModuleGlobals_->find(name);
      if (baseIt != baseModuleGlobals_->end()) {
        *out = baseIt->second;
        return true;
      }
    }
    for (auto frameIt = globals_stack_.rbegin(); frameIt != globals_stack_.rend(); ++frameIt) {
      auto pushedIt = frameIt->first.find(name);
      if (pushedIt != frameIt->first.end()) {
        *out = pushedIt->second;
        return true;
      }
    }
    return false;
  }

  std::shared_ptr<std::unordered_map<std::string, Value>>
  moduleGlobalsForChunkPublic(const BytecodeChunk *chunk) {
    return moduleGlobalsForChunk(chunk);
  }
  void persistModuleGlobalPublic(const std::string &name, const Value &value) {
    const auto &cf = currentFrame();
    if (cf.closure_id == 0)
      return;
    auto *closure = heap_.closure(cf.closure_id);
    auto closure_mg = closureModuleGlobals(closure);
    if (!closure_mg)
      return;
    (*closure_mg)[name] = value;
    if (frame_count_ > 0) {
      auto &wf = frame_arena_[frame_count_ - 1];
      if (std::find(wf.written_globals.begin(), wf.written_globals.end(), name) ==
          wf.written_globals.end()) {
        wf.written_globals.push_back(name);
      }
    }
  }
  [[nodiscard]] GCRoot makeRoot(const Value &value) { return GCRoot(*this, value); }
  ObjectRef createHostObject();
  ArrayRef createHostArray();
  StringRef createRuntimeString(std::string value);
  size_t getRuntimeStringLength(StringRef string_ref);
  uint32_t getStringId(const Value &str);
  void setHostObjectField(ObjectRef object_ref, const std::string &key, Value value);
  // Runtime-ABI seam (JitRuntimeBridges array_set): the interpreter's
  // ARRAY_SET falls through to set/object semantics when the container is
  // not an array (VMCollections.cpp) - including the object GC write
  // barrier and frozen-object checks - and JIT-compiled code must see the
  // exact same behavior. Returns the container word the interpreter would
  // push (the container on success; val on bail to match the old contract).
  uint64_t indexAssignPublic(uint64_t container_bits, uint64_t key_bits, uint64_t val_bits);

  // Runtime-ABI seam (JitRuntimeBridges object_get): the interpreter's
  // OBJECT_GET handles non-object receivers too - array len/index access,
  // string member access, interval/timeout objects, function-object
  // properties. JIT member access lowers to object_get bridges without
  // proving the receiver is an object, so the bridges must run the full
  // chain; without this, tokens.len on an ARRAY read as null and the
  // self-hosted parser's at()/advance() always saw EOF, hanging parses in
  // an infinite loop the moment `at` tiered. True when *out is set.
  bool memberGetPublic(uint64_t receiver_bits, uint64_t key_bits, Value *out,
                       bool *cacheable = nullptr);
  void pushHostArrayValue(ArrayRef array_ref, Value value);

  // Array helpers
  size_t getHostArrayLength(ArrayRef array_ref);
  Value execLengthOp(Value v);
  Value execLengthOpPublic(Value v) { return execLengthOp(v); }
  void execNegatePublic() { execNegate(); }
  Value getHostArrayValue(ArrayRef array_ref, size_t index);
  void setHostArrayValue(ArrayRef array_ref, size_t index, Value value);
  Value popHostArrayValue(ArrayRef array_ref);
  void insertHostArrayValue(ArrayRef array_ref, size_t index, Value value);
  Value removeHostArrayValue(ArrayRef array_ref, size_t index);

  // Range helpers
  bool isInRange(RangeRef range_ref, int64_t value);

  // Enum helpers
  uint32_t registerEnumType(const std::string &name, const std::vector<std::string> &variants);
  EnumRef createEnum(uint32_t typeId, uint32_t tag, size_t payloadCount);
  uint32_t getEnumTag(EnumRef enum_ref);
  Value getEnumPayload(EnumRef enum_ref, size_t index);
  void setEnumPayload(EnumRef enum_ref, size_t index, const Value &value);
  uint32_t getEnumPayloadCount(EnumRef enum_ref);
  std::string getEnumTypeName(uint32_t typeId) const;
  std::string getEnumVariantName(uint32_t typeId, uint32_t tag) const;
  uint32_t getEnumTypeVariantCount(uint32_t typeId) const;

  // Membership helpers
  bool arrayContains(ArrayRef array_ref, const Value &value);
  bool objectHasKey(ObjectRef object_ref, const std::string &key);

  // Iterator helpers
  IteratorRef createIterator(const Value &iterable);
  Value iteratorNext(IteratorRef iterRef);

  // Object helpers
  std::vector<std::string> getHostObjectKeys(ObjectRef object_ref);
  std::vector<std::pair<std::string, Value>> getHostObjectEntries(ObjectRef object_ref);
  bool hasHostObjectField(ObjectRef object_ref, const std::string &key);
  Value getHostObjectField(ObjectRef object_ref, const std::string &key);
  bool deleteHostObjectField(ObjectRef object_ref, const std::string &key);
  void setHostObjectFrozen(ObjectRef object_ref, bool frozen);
  void setHostObjectSealed(ObjectRef object_ref, bool sealed);

  // Function calling
  Value callHostFunction(const Value &fn, const std::vector<Value> &args);

  // General function call (handles both VM closures and host functions)
  Value callFunction(const Value &fn, const std::vector<Value> &args);

  // Call a method on a receiver (canonical method call)
  Value callMethod(Value receiver, uint32_t method_name_id, const std::vector<Value> &args);

  // Call super method
  Value callSuper(Value receiver, uint32_t method_id, const std::vector<Value> &args);

  void addIntervalResult(uint32_t id, Value result) { interval_results_[id] = std::move(result); }
  void addTimeoutResult(uint32_t id, Value result) { timeout_results_[id] = std::move(result); }
  Value getIntervalResult(uint32_t id) const {
    auto it = interval_results_.find(id);
    return (it != interval_results_.end()) ? it->second : Value::makeNull();
  }
  Value getTimeoutResult(uint32_t id) const {
    auto it = timeout_results_.find(id);
    return (it != timeout_results_.end()) ? it->second : Value::makeNull();
  }

  // Prototype system - methods on types
  void registerPrototypeMethod(const std::string &typeName, const std::string &methodName,
                               uint32_t hostFuncIndex);
  void registerPrototypeMethodByName(const std::string &typeName, const std::string &methodName,
                                     const std::string &funcName);
  std::optional<uint32_t> getPrototypeMethod(const Value &value, const std::string &methodName);
  // Method value for a receiver, mirroring the interpreter's prototype +
  // module monkey-patch steps: checks both the lowercase and capitalized
  // module globals like VMControlFlow's CALL_METHOD step 1.5, and returns
  // patched closures/functions as Values (getPrototypeMethod collapses
  // those to a host-index 0 sentinel). Used by the ORC call_method bridge.
  Value getPrototypeMethodValue(const Value &value, const std::string &methodName);
  std::vector<std::string> getPrototypeMethods(const Value &value);

  // Resolve a function object id to its BytecodeFunction across the chunk
  // set (current, main, persistent, module) - mirrors the interpreter's
  // CALL_METHOD first-param "self" detection lookup.
  const BytecodeFunction *resolveFunctionFromId(uint32_t function_index) const;

  // Protocol system
  void registerProtocol(const std::string &protocolName,
                        const std::unordered_set<std::string> &methods);
  void registerProtocolImpl(const std::string &protocolName, const std::string &typeName);
  bool typeImplementsProtocol(const std::string &typeName, const std::string &protocolName) const;
  std::unordered_set<std::string> getTypeProtocols(const std::string &typeName) const;
  std::unordered_set<std::string> getProtocolMethods(const std::string &protocolName) const;
  std::vector<std::string> getProtocolNames() const;
  std::string getTypeName(const Value &value) const;

  // Get registered host functions (for copying to options)
  utils::RobinHoodHashMap<std::string, BytecodeHostFunction> &getHostFunctions() {
    return host_functions;
  }
  const utils::RobinHoodHashMap<std::string, BytecodeHostFunction> &getHostFunctions() const {
    return host_functions;
  }
  const std::vector<std::string> &getHostFunctionNames() const { return host_function_names_; }
  std::optional<std::string> getHostFunctionName(uint32_t index) const;

  // --- Host function introspection (hvdb) ---
  //
  // Derived entirely from the live registry; nothing here is a hand-kept list.
  // Rows come out in host-function-index order.
  std::vector<HostFunctionInfo> getHostFunctionInfo() const;
  std::optional<HostFunctionInfo> getHostFunctionInfoByName(const std::string &name) const;

  void setHostModuleScope(std::string scope) { host_module_scope_ = std::move(scope); }
  const std::string &hostModuleScope() const { return host_module_scope_; }

  // Overrides the scope-derived module label. Used where the owner is known
  // only outside registerHostFunction, e.g. a bridge that writes into the
  // flat host-function map and is applied when that map is registered.
  void setHostFunctionModule(const std::string &name, std::string module) {
    auto &meta = host_function_meta_[name];
    meta.module = std::move(module);
    meta.module_explicit = true;
  }

  // Restores the previous module label on scope exit, so a nested or early
  // return cannot leave registrations attributed to the wrong module.
  class HostModuleScope {
  public:
    HostModuleScope(VM &vm, std::string scope) : vm_(vm), previous_(vm.hostModuleScope()) {
      vm_.setHostModuleScope(std::move(scope));
      ++vm_.host_module_scope_depth_;
    }
    ~HostModuleScope() {
      vm_.setHostModuleScope(previous_);
      --vm_.host_module_scope_depth_;
    }
    HostModuleScope(const HostModuleScope &) = delete;
    HostModuleScope &operator=(const HostModuleScope &) = delete;

  private:
    VM &vm_;
    std::string previous_;
  };

  uint64_t pinExternalRoot(const Value &value, const char *site = "?");
  bool unpinExternalRoot(uint64_t root_id);

  // =====================================================================
  // Fiber-suspending blocking host calls (A+C threading model).
  //
  // Host functions with slow/blocking implementations call
  // runBlockingHostCall(job, lift) unconditionally — the context decides
  // the mode, authors never branch:
  //
  //   goroutine context + live event queue: job() runs on an EventQueue
  //     worker thread and returns a shared_ptr<void> (any C++ result;
  //     never a Value — Values never cross threads). The completion
  //     event carries the cell; on the VM thread lift(cell) builds the
  //     result Value and Scheduler::resumeExternalWithValue parks->
  //     resumes the goroutine. The VM thread never blocks on the I/O.
  //
  //   no goroutine / no queue: job runs inline on the VM thread and
  //     lift(job()) returns directly — cost identical to a plain
  //     synchronous host call.
  //
  // Suspend case returns Value::makePending(token); the CALL epilogue
  // parks the current goroutine on that token.
  //
  // GC note: lift may capture Values (host-object ids etc.). lift runs
  // on the VM thread but survives across a suspension where GC can
  // run, so pending records pin those captures via external roots —
  // the registerCallback discipline.
  // =====================================================================
  using AsyncCxxResult = havel::compiler::AsyncCxxResult;
  struct PendingHostCall {
    std::function<Value(const AsyncCxxResult &)> vm_lift;
  };
  std::unordered_map<uint32_t, PendingHostCall> pending_host_calls_;
  std::mutex pending_host_calls_mutex_;
  uint32_t next_pending_token_ = 1;

  template <typename JobFn, typename LiftFn> Value runBlockingHostCall(JobFn &&job, LiftFn &&lift) {
    auto *sched = getScheduler();
    // The async-park path requires ONE more precondition besides a live
    // scheduler+queue: the VM must be dispatching inside a goroutine fiber
    // (current_executing_fiber_ non-null). Conditional-hotkey predicate
    // eval callbacks (run via callFunctionSync from drainPendingVarChanges)
    // execute between goroutine ticks with no fiber executing, but
    // scheduler_->current() may STILL be a stale pointer: engines that don't
    // clear it on handleSuspended/yield (ExecutionEngine) leak it. Without
    // this check the Pending token escapes into parkIfPendingCallResult with
    // no fiber to park on, the result is neutralized to null, and the
    // conditional evaluates to false — conditional hotkeys silently die.
    bool can_park = sched && sched->current() && current_executing_fiber_ && event_queue_ &&
                    !event_queue_->isShutdown();
    if (can_park) {
      uint32_t token;
      {
        std::lock_guard<std::mutex> lock(pending_host_calls_mutex_);
        token = next_pending_token_++;
        pending_host_calls_[token] = PendingHostCall{std::forward<LiftFn>(lift)};
      }
      if (std::getenv("HAVEL_TRACE_PENDING")) {
        ::havel::error("[VM] pending-create token={} fiber={} gid={} fn={}",
                       token,
                       static_cast<const void *>(current_executing_fiber_),
                       sched->current() ? sched->current()->id : 0,
                       frame_count_ > 0 && frame_arena_[frame_count_ - 1].function
                           ? frame_arena_[frame_count_ - 1].function->name
                           : std::string("<none>"));
      }
      auto *eq = event_queue_;
      eq->postToWorker([eq, token, job = std::forward<JobFn>(job)]() {
        // ---- worker thread: C++ in, C++ out, no VM/Value access ----
        AsyncCxxResult cell;
        try {
          cell = job();
        } catch (const std::exception &e) {
          ::havel::error("[async host call] job threw: {}", e.what());
        } catch (...) {
          ::havel::error("[async host call] job threw unknown exception");
        }
        // Deliver. EventQueue drops events post-shutdown; the cell is
        // a shared_ptr so the memory is freed wherever the last
        // reference dies (here or in the handler).
        eq->push(Event(EventType::ASYNC_HOST_COMPLETE, token, new AsyncCxxResult(std::move(cell))));
      });
      return Value::makePending(token);
    }
    // Synchronous fallback: identical cost to today's blocking call.
    return lift(job());
  }

  // VM thread: handle a completed async host call. Runs the lift to
  // build the result Value and resumes the parked goroutine.
  void handleAsyncHostComplete(uint32_t token, const AsyncCxxResult &cell);

  // CALL epilogue helper for both dispatch paths (fast op_CALL and slow
  // op_default): if the just-executed CALL left a Pending marker on the
  // stack, park the current goroutine on the pending token (WaitHandle::
  // EXTERNAL) and return true so the dispatcher suspends. Returns false
  // for ordinary results. A Pending with no matching current goroutine
  // is a broken invariant: log loudly and neutralize to null.
  bool parkIfPendingCallResult() {
    if (!scheduler_ || !current_executing_fiber_ || stack.empty()) {
      if (!stack.empty() && stack.back().isPending()) {
        ::havel::error("[VM] Pending host-call result outside goroutine "
                       "context; check runBlockingHostCall preconditions "
                       "(sched={}, fiber={}, frames={}, fn={}, gid={}, token={})",
                       static_cast<const void *>(scheduler_),
                       static_cast<const void *>(current_executing_fiber_),
                       frame_count_,
                       frame_count_ > 0 && frame_arena_[frame_count_ - 1].function
                           ? frame_arena_[frame_count_ - 1].function->name
                           : std::string("<none>"),
                       scheduler_ && scheduler_->current()
                           ? scheduler_->current()->id
                           : 0,
                       stack.back().asPendingToken());
        stack.back() = Value::makeNull();
      }
      return false;
    }
    Value top = stack.back();
    if (!top.isPending())
      return false;
    uint32_t token = top.asPendingToken();
    Scheduler::Goroutine *g = scheduler_->current();
    if (g && g->fiber == current_executing_fiber_) {
      {
        std::lock_guard<std::mutex> wm(g->wait_handle_mutex_);
        g->wait_handle.set_external(token);
      }
      last_suspension_reason_ = static_cast<uint8_t>(Scheduler::SuspensionReason::AWAIT);
      last_suspension_context_ = nullptr;
      suspension_requested_ = false;
      return true;
    }
    ::havel::error("[VM] Pending value escaped without a matching current "
                   "goroutine (token {})",
                   token);
    stack.back() = Value::makeNull();
    return false;
  }

  // Shared post-CALL epilogue for BOTH dispatch paths (inline fast
  // op_CALL and slow op_default). The order here is load-bearing and
  // existed as two hand-copied sequences that drifted once (79ef216c:
  // the fast path checked the tick budget BEFORE parking, orphaning a
  // Pending marker as a live stack value). One helper makes drift
  // structurally impossible.
  //
  // Returns the action the caller must take:
  //   CallEpilogue::Parked          — the goroutine parked on a Pending
  //                                   token; suspend (fast path: return,
  //                                   slow path: return).
  //   CallEpilogue::BudgetExhausted — the tick budget ran out with no
  //                                   Pending on the stack; fast path:
  //                                   return, slow path: goto
  //                                   slow_dispatch_fallback.
  //   CallEpilogue::Continue        — ordinary result; keep dispatching.
  // Exit-requested is NOT handled here: the fast path returns and the
  // slow path goes to slow_dispatch_fallback, and both also re-check it
  // at their own sites (mirrors the pre-helper behavior exactly).
  enum class CallEpilogue { Parked, BudgetExhausted, Continue };
  CallEpilogue finishCallEpilogue() {
    // Pending first — park BEFORE any budget decision, or a budget
    // exhaustion in this window orphans the marker (79ef216c).
    if (!stack.empty() && stack.back().isPending()) {
      if (parkIfPendingCallResult())
        return CallEpilogue::Parked;
      // parkIfPendingCallResult() returned false with a Pending still on
      // the stack: it either neutralized it to null (broken invariant,
      // already logged) or there is no goroutine context — in both cases
      // the marker is gone from the stack top, so fall through to the
      // budget check with an ordinary value.
    }
    if (tickBudgetExhausted())
      return CallEpilogue::BudgetExhausted;
    return CallEpilogue::Continue;
  }
  void pinModuleCacheExports(const std::string &key, const Value &exports);
  std::optional<Value> externalRootValue(uint64_t root_id) const;
  size_t externalRootCount() const { return heap_.externalRootCount(); }

  // Callback system - VM owns closures, systems use opaque IDs
  CallbackId registerCallback(const Value &closure);
  Value invokeCallback(CallbackId id, const std::vector<Value> &args = {});
  void releaseCallback(CallbackId id);
  bool isValidCallback(CallbackId id) const;

  // Callback pins are external roots (registerCallback returns the root id
  // as the CallbackId). A binding that is still live at shutdown - a hotkey
  // action/condition closure, an event-listener callback - kept its pin for
  // the whole process, and nothing released it: ~VM drained
  // host_function_gc_roots_, module_cache_gc_roots_ and
  // tracked_external_roots_, but NOT the callback pins. Measured 263 pins
  // still live at shutdown for a 130-hotkey config (every hotkey pins an
  // action closure and a conditional one pins a condition closure too).
  //
  // Every registered callback id is recorded here and released by ~VM, so a
  // shutdown ends with zero live external roots. releaseCallback() erases
  // the id from this set when the binding is removed mid-session, so the
  // drain and the mid-session release never double-unpin (unpin is
  // idempotent anyway).
  std::unordered_set<CallbackId> callback_root_ids_;

  // Timeout closure pinning - keeps callback closures alive until timer fires
  // or is cancelled. Returns the callback ID for the pinned closure.
  CallbackId pinTimeoutClosure(uint32_t timeout_id, const Value &closure);
  void releaseTimeoutClosure(uint32_t timeout_id);
  // Same, for intervals: both the sweep hook and interval.stop land here.
  void releaseIntervalClosure(uint32_t interval_id);
  bool isTimeoutClosurePinned(uint32_t timeout_id) const;

  // ========== IMAGE HELPERS ==========
  // Set timer check callback - called periodically during script execution
  void setTimerCheckFunction(TimerCheckFunction func) { timer_check_func_ = std::move(func); }

  // Value utility functions
  bool isNull(const Value &value) const;
  bool isTruthy(const Value &value);
  std::optional<int64_t> parseDuration(const Value &value) const;
  // Milliseconds from now until the next occurrence of a wall-clock target
  // parsed from a sleepUntil() spec string ("13:10", "thursday 8:00").
  std::optional<int64_t> parseSleepUntilTarget(const Value &value) const;

  // Sleep for duration_ms, suspending the running fiber instead of blocking
  // when a scheduler is active. Used by sleep(), sleep_ms() and sleepUntil().
  void suspendOrSleepMs(int64_t duration_ms);

  // Image helpers - create GC-managed images
  VMImage createImage(int width, int height, int stride, PixelFormat format, const uint8_t *data);
  VMImage createImageFromRGBA(int width, int height, const std::vector<uint8_t> &rgbaData);

  // ============================================================================
  // Execution Context System - Isolated execution with shared globals
  // ============================================================================

  // Thread-safe global variable access
  void setGlobalThreadSafe(const std::string &name, Value value);
  std::optional<Value> getGlobalThreadSafe(const std::string &name) const;

  // Get all globals (for module export collection)
  const std::unordered_map<std::string, Value> &getAllGlobals() const { return globals; }

  // Every global name a script-level READ can currently reach.
  //
  // getAllGlobals() returns only the AMBIENT map. During a module call the
  // ambient is the module's sandbox, and the calling script's own globals
  // live on globals_stack_ (pushed by installModuleGlobals). The runtime
  // resolves names through the full chain - ambient, host-function globals,
  // the module base layer, then the pushed frames innermost-first - so the
  // compiler's name resolution must see the same set, or code compiled at
  // runtime (eval) reports the caller's own functions as unresolved
  // identifiers while the runtime would have resolved them.
  //
  // This walks the same chain findGlobalValueByName does.
  void collectVisibleGlobalNames(std::unordered_set<std::string> &out) const {
    for (const auto &entry : globals)
      out.insert(entry.first);
    for (const auto &entry : host_function_globals_)
      out.insert(entry.first);
    if (baseModuleGlobals_) {
      for (const auto &entry : *baseModuleGlobals_)
        out.insert(entry.first);
    }
    for (const auto &frame : globals_stack_) {
      for (const auto &entry : frame.first)
        out.insert(entry.first);
    }
  }

  // Get _G as object (for module exports)
  Value getGlobalObject() { return globals["_G"]; }

  void setGlobalObject(const std::string &name, const Value &value) { globals[name] = value; }

  Value runInContext(const std::string &source, Value context);

  Value deepMaterializeStrings(Value value, const BytecodeChunk *chunk);
  Value deepMaterializeStrings(Value value, const BytecodeChunk *chunk,
                               std::unordered_set<uint32_t> &visited);
  Value
  deepWrapModuleFunctions(Value value, std::shared_ptr<BytecodeChunk> chunk,
                          std::shared_ptr<std::unordered_map<std::string, Value>> moduleGlobals,
                          const std::string &canonicalKey, const std::string &fieldPath,
                          int depth = 0,
                          std::shared_ptr<std::unordered_set<uint32_t>> visited = nullptr);

  Value loadModule(const std::string &path);
  Value loadScript(const std::string &path);
  // Globals serialization for .hvc cache
  // An imported closure (defined in another module) is serialized as a
  // ClosureImportRef { modulePath, functionName } so warm loads can re-bind
  // it. Local closures are skipped: they are recreated from the module's own
  // chunk on restore.
  struct ClosureImportRef {
    std::string modulePath;
    std::string functionName;
    std::string globalName; // the name in the importing module's globals
  };
  std::vector<uint8_t> serializeGlobals(const std::unordered_map<std::string, Value> &globals,
                                        const std::string &thisModuleKey = "");
  std::unordered_map<std::string, Value>
  deserializeGlobals(std::span<const uint8_t> data,
                     std::vector<ClosureImportRef> *outRefs = nullptr);
  void writeGlobalsToHvc(const std::string &hvcPath, const std::vector<uint8_t> &globalsData);
  std::optional<std::vector<uint8_t>> readGlobalsFromHvc(const std::string &hvcPath);
  bool deserializeGlobalsFromHvc(const std::string &hvcPath,
                                 std::unordered_map<std::string, Value> &outGlobals,
                                 std::vector<ClosureImportRef> *outRefs = nullptr);
  void registerLazyModule(const std::string &name, std::function<void(struct VMApi &)> initFn,
                          const std::vector<std::string> &aliases = {});
  bool ensureModuleLoaded(const std::string &name);
  bool isLazyModuleRegistered(const std::string &name) const;
  // Returns the real module name if `name` is a registered alias of a lazy
  // module (e.g. "cfg" -> "config"), empty string otherwise.
  std::string resolveLazyAliasName(const std::string &name) const;
  // True when `value` is a namespace object synthesized by
  // buildNamespaceGlobals() from dotted host functions (every field is a
  // host fn). `use window` must NOT short-circuit on such a namespace when
  // a same-named .hv module source exists — the module would never load.
  bool isCallableNamespaceObject(Value value) const;
  // True when `value` is a native namespace object that a same-named .hv
  // module must be merged INTO: at least one host function, and every other
  // entry is a scalar constant (the `process` namespace carries the SIG*
  // numbers next to its host functions - a namespace is not only host
  // functions). `use { capture } from "process"` must reach
  // modules/std/process.hv, not stop at the native namespace object.
  bool isHostFnNamespaceObject(Value value) const;
  void activateLazyModule(const std::string &name);
  bool isLazyModuleLoaded(const std::string &name) const;
  void addModuleSearchPath(const std::string &path) { moduleLoader_.addSearchPath(path); }
  void setCurrentScriptDir(const std::string &dir) { current_script_dir_ = dir; }
  const std::string &currentScriptDir() const { return current_script_dir_; }

  ModuleLoader &moduleLoader() { return moduleLoader_; }
  void setPluginLoader(havel::Loader *loader) { pluginLoader_ = loader; }
  havel::Loader *pluginLoader() const { return pluginLoader_; }

  // Thread-safe module loading: check if module is currently loading,
  // wait if another goroutine is loading it, or register current load.
  // Returns true if the module was found in cache after waiting.
  bool enterModuleLoading(const std::string &canonicalKey);
  // Erase from modules_loading_ and notify waiters.
  void moduleLoadDone(const std::string &canonicalKey);

  // Get the current bytecode chunk (for execution contexts)
  const BytecodeChunk *getCurrentChunk() const { return current_chunk; }
  void setCurrentChunkPublic(const BytecodeChunk *chunk) { current_chunk = chunk; }
  void setCurrentChunk(const BytecodeChunk *chunk) { current_chunk = chunk; }
  void storeMainChunk(std::shared_ptr<BytecodeChunk> chunk) {
    main_chunk_ = std::move(chunk);
    current_chunk = main_chunk_.get();
  }
  void setMainChunkShared(const std::shared_ptr<BytecodeChunk> &chunk) {
    main_chunk_ = chunk;
    current_chunk = main_chunk_.get();
  }
  const std::shared_ptr<BytecodeChunk> &getMainChunk() const { return main_chunk_; }
  std::unordered_map<std::string, Value> &getGlobals() { return globals; }
  const std::unordered_map<std::string, Value> &getGlobals() const { return globals; }
  auto &hostFunctionGlobals() { return host_function_globals_; }
  const auto &hostFunctionGlobals() const { return host_function_globals_; }
  bool hasGlobalPublic(const std::string &name) const {
    return globals.find(name) != globals.end();
  }
  bool isHostFunctionGlobal(const std::string &name) const {
    return host_function_globals_.find(name) != host_function_globals_.end();
  }
  void storeReplChunk(std::shared_ptr<BytecodeChunk> chunk) {
    repl_chunks_.push_back(chunk);
    if (repl_chunks_.size() > 64) {
      repl_chunks_.erase(repl_chunks_.begin());
    }
    current_chunk = chunk.get();
  }
  void storePersistentChunk(std::shared_ptr<BytecodeChunk> chunk) {
    persistent_chunks_.push_back(std::move(chunk));
    if (persistent_chunks_.size() > 64) {
      persistent_chunks_.erase(persistent_chunks_.begin());
    }
  }

  // Resolve the shared_ptr that owns `raw`, so callers can pin a chunk alive
  // while holding only a raw pointer (e.g. RuntimeClosure::chunk).
  // Returns nullptr if no VM-owned shared_ptr currently references `raw`.
  // Important: a null return strongly implies `raw` is already dangling.
  std::shared_ptr<BytecodeChunk> findOwningChunk(const BytecodeChunk *raw) const;

  // Normalize a callable Value to a closure form pinned to its owning chunk.
  //
  // Accepts Value::FunctionObjId or Value::ClosureId. For FunctionObjId,
  // searches current_chunk → main_chunk_ → persistent_chunks_ → module_chunks_
  // for the function, allocates a RuntimeClosure with chunk_ref pinned, and
  // returns Value::makeClosureId(...). For ClosureId, returns the input
  // unchanged. Returns Null Value on failure (no chunk found / not callable).
  //
  // Use this whenever a spawner wants to enqueue a callable that may outlive
  // the VM's current_chunk (goroutines, hotkeys, timers, persistent callbacks).
  Value pinCallableAsClosure(Value callable);

  void clearPersistentChunks() { persistent_chunks_.clear(); }

  // Resolve a Value that might be a string to an actual string
  std::string resolveStringKey(const Value &value) const;

  // Resolve a Value that might be StringId or StringValId to an actual string
  // Returns empty string if not a string type
  std::string getStringValue(const Value &value) const {
    if (value.isStringValId() || value.isStringId()) {
      return resolveStringKey(value);
    }
    return "";
  }

  /** Injected embedder context; null if VM was default-constructed. */
  const HostContext *hostContext() const { return context_; }

private:
  std::atomic<uint32_t> active_hotkey_executions_{0};
  mutable std::recursive_mutex execution_mutex_; // Main VM execution lock
  bool jit_tail_call_occurred_ = false;

  uint32_t app_args_array_id_ = 0;
  std::vector<std::string> program_args_;
  std::function<void()> restart_callback_;
  HotFunctionCallback hot_func_cb_;
  std::unique_ptr<CompilerBackend> backend_;
  bool tiering_enabled_ = false;
  uint64_t tier1_threshold_ = 1000;
  uint64_t tier2_threshold_ = 10000;
  // Function-size bounds for tier decisions (TODO #25): huge functions
  // are not worth tier-1 codegen cost until proven hotter; anything above
  // the hard cap never tiers (compile cost dwarfs interpreter time on a
  // single pass).
  uint32_t tier1_max_instructions_ = 20000;
  uint32_t tier2_max_instructions_ = 8000;
  std::unordered_set<std::string> tier1_compiled_;
  std::unordered_set<std::string> tier2_compiled_;
  std::unordered_set<std::string> tier2_queued_or_compiling_;
  std::mutex tier2_queue_mutex_;
  std::queue<BytecodeFunction> tier2_queue_;
  std::atomic<bool> vm_in_execute_{false};
  uint32_t native_jit_depth_ = 0;

public:
  // Live-JIT-frame gate entry/exit (used by Backend.hpp's
  // NativeJitFrameScope through the free functions in VM.cpp).
  void nativeJitFrameEnter() { native_jit_depth_++; }
  void nativeJitFrameExit() { native_jit_depth_--; }

private:
  std::atomic<uint64_t> tier1_transition_count_{0};
  std::atomic<uint64_t> tier1_refused_count_{0};
  std::atomic<uint64_t> tier2_enqueue_count_{0};
  std::atomic<uint64_t> tier2_compile_count_{0};
  std::atomic<uint64_t> tier2_skip_duplicate_count_{0};
  std::atomic<uint64_t> trace_hot_count_{0};
  std::unordered_set<uint64_t> hot_trace_sites_;
  std::unordered_set<uint64_t> tier2_backedge_sites_;
  std::mutex hot_trace_mutex_;
  HotTraceCallback hot_trace_cb_;
  bool tier2_flush_on_shutdown_ = false;
  bool headlessMode_ = false;
  uint32_t jit_active_closure_id_ = 0;
  std::function<void(VM &)> post_reset_setup_;
  int gc_suspend_counter_ = 0;
  void *serviceRegistry_ = nullptr;
  bool inline_yield_active_ = false;

  // ============================================================================
  // Inline Cache for hot operations (ARRAY_GET, ARRAY_SET, etc.)
  // ============================================================================

  // Inline cache entry for array operations
  struct ArrayInlineCache {
    // Cache key: (array_id << 32) | instruction_ip
    uint64_t key = 0;

    // Cached type information
    bool is_valid = false;
    bool is_string = false;
    bool is_array = false;
    bool is_object = false;

    // For arrays: direct pointer to array data
    GCHeap::ArrayEntry *array_ptr = nullptr;
    bool array_frozen = false;

    // For strings: direct pointer to string data
    const std::string *string_ptr = nullptr;

    // For objects: cached property offset (if object has hidden class)
    uint32_t property_offset = 0;

    // Cache statistics
    uint32_t hits = 0;
    uint32_t misses = 0;

    void invalidate() {
      is_valid = false;
      is_string = false;
      is_array = false;
      is_object = false;
      array_ptr = nullptr;
      array_frozen = false;
      string_ptr = nullptr;
      property_offset = 0;
    }
  };

  // Inline cache for array operations (ARRAY_GET, ARRAY_SET, ARRAY_LEN)
  // Keyed by (array_id << 32) | instruction_ip
  std::unordered_map<uint64_t, ArrayInlineCache> array_inline_cache_;

  // Inline cache for property access (OBJECT_GET, OBJECT_SET)
  // Keyed by (object_id << 32) | property_name_id
  struct PropertyInlineCache {
    uint64_t key = 0;
    bool is_valid = false;
    uint32_t property_offset = 0;
    uint32_t object_id = 0;
    bool is_object = false;
    uint32_t hits = 0;
    uint32_t misses = 0;

    void invalidate() {
      is_valid = false;
      property_offset = 0;
      object_id = 0;
      is_object = false;
    }
  };

  std::unordered_map<uint64_t, PropertyInlineCache> property_inline_cache_;

  // Inline cache for iterator operations (ITER_NEXT)
  struct IteratorInlineCache {
    uint64_t key = 0;
    bool is_valid = false;
    uint32_t iterator_id = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;

    void invalidate() {
      is_valid = false;
      iterator_id = 0;
    }
  };

  std::unordered_map<uint64_t, IteratorInlineCache> iterator_inline_cache_;

  // Inline cache for string operations (STRING_GET_FAST)
  // Keyed by (string_id << 32) | instruction_ip
  struct StringInlineCache {
    uint64_t key = 0;
    bool is_valid = false;
    const std::string *string_ptr = nullptr;
    int64_t num_codepoints = 0;
    uint32_t hits = 0;
    uint32_t misses = 0;

    void invalidate() {
      is_valid = false;
      string_ptr = nullptr;
      num_codepoints = 0;
    }
  };

  // Inline cache for string operations (STRING_GET_FAST)
  // Keyed by (string_id << 32) | instruction_ip
  std::unordered_map<uint64_t, StringInlineCache> string_inline_cache_;

  // Global inline cache configuration
  static constexpr size_t MAX_INLINE_CACHE_SIZE = 4096;
  static constexpr uint32_t INLINE_CACHE_THRESHOLD = 10; // Start caching after N executions

  // Helper functions for inline cache
  ArrayInlineCache &getArrayInlineCache(uint32_t array_id, uint32_t ip);
  PropertyInlineCache &getPropertyInlineCache(uint32_t object_id, uint32_t name_id);
  IteratorInlineCache &getIteratorInlineCache(uint32_t iterator_id);
  StringInlineCache &getStringInlineCache(uint32_t string_id, uint32_t ip);

  void invalidateArrayInlineCache(uint32_t array_id);
  void invalidatePropertyInlineCache(uint32_t object_id, uint32_t name_id);
  void invalidateIteratorInlineCache(uint32_t iterator_id);
  void invalidateStringInlineCache(uint32_t string_id);

  // Clean up old cache entries if cache grows too large
  void trimInlineCaches();
  void printInlineCacheStats() const;

public:
  bool isInExecute() const { return vm_in_execute_.load(std::memory_order_acquire); }
  void setServiceRegistry(void *sr) { serviceRegistry_ = sr; }
  void *getServiceRegistry() const { return serviceRegistry_; }

  // RAII guard for vm_in_execute_. Ensures the flag is cleared on
  // exception escape, preventing executeFrame() from being permanently
  // locked out (ExecutionEngine.cpp:108 returns early while true).
  struct ExecuteGuard {
    std::atomic<bool> &flag;
    explicit ExecuteGuard(std::atomic<bool> &f) : flag(f) {
      flag.store(true, std::memory_order_release);
    }
    ~ExecuteGuard() { flag.store(false, std::memory_order_release); }
    ExecuteGuard(const ExecuteGuard &) = delete;
    ExecuteGuard &operator=(const ExecuteGuard &) = delete;
  };

  // =====================================================================
  // VM-thread ownership guard (debug builds).
  //
  // The invariant: Havel state (stack, frames, heap, globals) is
  // touched by at most one thread at a time. Different threads may
  // LEGITIMATELY take turns driving the VM (main thread runs
  // vm->execute(); the EventListener event-loop thread runs
  // executeFrame(); any thread may run callFunctionSync) — but never
  // concurrently, and foreign threads must never mutate VM state
  // while the owner thread is inside dispatch.
  //
  // runDispatchLoop() latches dispatch_thread_ to whichever thread
  // enters it and clears the latch on exit. While latched, the
  // HAVEL_ASSERT_VM_THREAD guard fires if any OTHER thread reaches a
  // VM-state choke point (invokeCallback, spawnGoroutine,
  // setGlobal, heap allocation). This makes cross-thread violations
  // (e.g. a detached timer thread calling invokeCallback while the
  // event thread is dispatching) crash loudly in debug instead of
  // corrupting state.
  // =====================================================================
#ifndef NDEBUG
  std::thread::id dispatch_thread_{};
  std::atomic<bool> dispatch_latched_{false};

  void latchDispatchThread() {
    // Nested re-entry (callFunctionSync inside dispatch) keeps latch.
    if (dispatch_latched_.load(std::memory_order_acquire)) {
      if (dispatch_thread_ != std::this_thread::get_id()) {
        fprintf(stderr,
                "[VM-THREAD-VIOLATION] thread %zu entered dispatch while "
                "thread %zu holds it\n",
                hash_thread_id(std::this_thread::get_id()), hash_thread_id(dispatch_thread_));
        abort();
      }
      return;
    }
    dispatch_thread_ = std::this_thread::get_id();
    dispatch_latched_.store(true, std::memory_order_release);
  }

  void unlatchDispatchThread() {
    if (dispatch_latched_.load(std::memory_order_acquire) &&
        dispatch_thread_ == std::this_thread::get_id()) {
      dispatch_latched_.store(false, std::memory_order_release);
      dispatch_thread_ = std::thread::id{};
    }
  }

  static size_t hash_thread_id(std::thread::id id) { return std::hash<std::thread::id>{}(id); }

  // Fire when a foreign thread touches VM state mid-dispatch: a
  // detached timer thread calling invokeCallback while the event
  // thread is dispatching crashes loudly here instead of corrupting
  // state. No-op in release builds.
  void assertVMThread(const char *what) {
    if (dispatch_latched_.load(std::memory_order_acquire) &&
        dispatch_thread_ != std::this_thread::get_id()) {
      fprintf(stderr,
              "[VM-THREAD-VIOLATION] %s called from foreign thread %zu "
              "while thread %zu owns dispatch\n",
              what, hash_thread_id(std::this_thread::get_id()), hash_thread_id(dispatch_thread_));
      abort();
    }
  }
#else
  void latchDispatchThread() {}
  void unlatchDispatchThread() {}
  void assertVMThread(const char *) {}
#endif

  void setPostResetSetup(std::function<void(VM &)> cb) { post_reset_setup_ = std::move(cb); }

public:
  // GC deferral for Runtime-ABI re-entry bridges (havel_vm_call* and
  // friends): while a JIT-compiled (or AOT) frame holds raw values in
  // native registers/spill slots above this C++ stack, no collection may
  // run - those values are not in any interpreter root set, so a
  // dispatch-checkpoint collection inside the nested call could free
  // them prematurely. Unlike resumeGC(), release does NOT attempt a
  // collection (the native frame is still live at that point); the
  // pending budget is picked up by the next dispatch-loop checkpoint
  // (no native frames) or the JIT backedge GC checkpoint (which spills
  // its frame's live values as extra roots).
  struct GCSuspendDeferGuard {
    VM *vm_;
    explicit GCSuspendDeferGuard(VM *v) : vm_(v) {
      if (vm_)
        vm_->gc_suspend_counter_++;
    }
    ~GCSuspendDeferGuard() {
      if (vm_ && --vm_->gc_suspend_counter_ < 0) {
        vm_->gc_suspend_counter_ = 0;
      }
    }
    GCSuspendDeferGuard(const GCSuspendDeferGuard &) = delete;
    GCSuspendDeferGuard &operator=(const GCSuspendDeferGuard &) = delete;
  };
  GCSuspendDeferGuard gcDeferGuardPublic() { return GCSuspendDeferGuard(this); }

  // Fast-tick budget disarm for synchronous host-function calls made from
  // a C++ caller (JIT bridges, timers, native re-entries). The tick-budget
  // cutoff is an interpreter-only protocol: a module-function wrapper that
  // unwinds on budget exhaustion returns a null placeholder and leaves its
  // frame live, and only the interpreted CALL/TAIL_CALL sites (doCall /
  // doTailCall, which read budget_unwind_no_result_) know how to resume
  // it. A C++ caller has no such site - receiving the null placeholder as
  // a real result corrupted the tiered self-hosted parse (compiled nud
  // called the $module_fn_ Identifier wrapper, the wrapper was cut off
  // mid-execution, and the parser built 'Unexpected token Identifier'
  // errors from the null node). Disarm for the duration of the host call;
  // the outer armed tick resumes when control returns to its dispatch
  // loop (the pump's own checkpoint).
  struct FastTickDisarmGuard {
    VM *vm_;
    uint64_t saved_budget_ = 0;
    explicit FastTickDisarmGuard(VM *v) : vm_(v) {
      if (vm_) {
        saved_budget_ = vm_->fast_tick_budget_;
        vm_->fast_tick_budget_ = 0;
      }
    }
    ~FastTickDisarmGuard() {
      if (vm_)
        vm_->fast_tick_budget_ = saved_budget_;
    }
    FastTickDisarmGuard(const FastTickDisarmGuard &) = delete;
    FastTickDisarmGuard &operator=(const FastTickDisarmGuard &) = delete;
  };
  FastTickDisarmGuard fastTickDisarmPublic() { return FastTickDisarmGuard(this); }

  // Live-JIT-frame gate for collections. Incremented for the duration of
  // every backend execute entry (TieredBackend::execute, the goroutine JIT
  // entry). While > 0, ordinary maybeCollectGarbage call sites defer:
  // compiled code holds object ids in native registers/spill slots no GC
  // root set scans, so a collection under the frame would sweep objects
  // only the native frame references (container ids are recycled after a
  // sweep - a stale id silently rebinds). The Cranelift loop checkpoint
  // bypasses the gate via maybeCollectGarbageAtJitCheckpoint because it
  // spills its frame's live values as extra roots first. Bridges that
  // already hold GCSuspendDeferGuard are unaffected (same deferral, wider).
  // enter/exit are free functions (defined in VM.cpp) because this header
  // is included before the VM class is complete.
  struct NativeJitFrameGuard;
  NativeJitFrameGuard nativeJitFrameGuardPublic();

  void suspendGC() { gc_suspend_counter_++; }
  void resumeGC() {
    if (--gc_suspend_counter_ <= 0) {
      gc_suspend_counter_ = 0;
      maybeCollectGarbage();
    }
  }
  void resumeGCWithFullCollect() {
    if (--gc_suspend_counter_ <= 0) {
      gc_suspend_counter_ = 0;
      collectGarbage();
    }
  }
  bool gcSuspended() const { return gc_suspend_counter_ > 0; }

public:
  void setAppArgs(uint32_t array_id) {
    app_args_array_id_ = array_id;
    auto it = globals.find("app");
    if (it != globals.end() && it->second.isObjectId()) {
      ObjectRef ref{it->second.asObjectId(), true};
      setHostObjectField(ref, "args", Value::makeArrayId(array_id));
    }
  }
  void setProgramArgs(const std::vector<std::string> &args) { program_args_ = args; }
  const std::vector<std::string> &getProgramArgs() const { return program_args_; }
  void setRestartCallback(std::function<void()> cb) { restart_callback_ = std::move(cb); }
  std::recursive_mutex &getExecutionMutex() const { return execution_mutex_; }
};

} // namespace havel::compiler

// std::formatter for GoroutineCallResult so havel::debug() can log it.
// GCC 16's libstdc++ statically asserts that every format-arg type has a
// formatter; enums have none by default. Defined at global scope: a
// `namespace std` block nested inside havel::compiler does not reopen ::std
// under clang + GCC 16 headers.
namespace std {
template <>
struct formatter<havel::compiler::VM::GoroutineCallResult, char> : formatter<string_view, char> {
  template <typename FormatContext>
  auto format(const havel::compiler::VM::GoroutineCallResult &r, FormatContext &ctx) const {
    string_view name = "Failed";
    switch (r) {
    case havel::compiler::VM::GoroutineCallResult::Interpreter:
      name = "Interpreter";
      break;
    case havel::compiler::VM::GoroutineCallResult::JITExecuted:
      name = "JITExecuted";
      break;
    case havel::compiler::VM::GoroutineCallResult::Failed:
      name = "Failed";
      break;
    }
    return formatter<string_view, char>::format(name, ctx);
  }
};
} // namespace std
