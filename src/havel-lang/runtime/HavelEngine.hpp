#pragma once

#include "../core/Value.hpp"
#include <cstdio>
#include "compiler/vm/ModuleCompilerHook.hpp"
#include "compiler/vm/VM.hpp"
#include "Modules.hpp"
#include "../compiler/runtime/EventQueue.hpp"
#include "events/EventRuntime.hpp"
#include "../../host/platform/FileWatcher.hpp"
#include "../../host/platform/WindowEventSource.hpp"
#include "../compiler/core/Pipeline.hpp"
#include "havel-lang/core/PipelineOptions.hpp"
#include "../compiler/core/BytecodeIR.hpp"
#include "../compiler/runtime/RuntimeSupport.hpp"
#ifdef HAVEL_ENABLE_LLVM
#include "../compiler/core/Backend.hpp"
#include "../compiler/BytecodeOrcJIT.h"
#endif
#include "HostAPI.hpp"
#include "../../modules/HostModules.hpp"
#ifndef ENABLE_MODULE_PLUGINS
#include "../../modules/ffi/FFIModule.hpp"
#endif
#include "../stdlib/BytecodeBuilderModule.hpp"
#include "../../host/ServiceRegistry.hpp"
#include "../../core/io/KeyMapModule.hpp"
#include "../../core/util/Env.hpp"
#include "../../utils/InstallPaths.hpp"
#include "../runtime/concurrency/WatcherRegistry.hpp"
#include "../runtime/concurrency/Scheduler.hpp"
#include "../runtime/concurrency/Fiber.hpp"
#include "../runtime/concurrency/DependencyTracker.hpp"
#include "core/config/ConfigManager.hpp"
#include "core/io/IO.hpp"
#include "core/hotkey/HotkeyManager.hpp"
#include "../stdlib/HotkeyModule.hpp"
#include "../stdlib/RuntimeErrorTracker.hpp"
#include "core/window/WindowManager.hpp"
#include "core/display/DisplayManager.hpp"
#include "core/BrightnessManager.hpp"
#include "core/automation/AutomationManager.hpp"
#include <filesystem>
#include <thread>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <sstream>
#include <cstdlib>
#include <algorithm>
#include <stdexcept>
#include <mutex>
#include <unordered_set>
#include <vector>
#include "utils/StartupTiming.hpp"

namespace havel {

struct EngineConfig {
  bool debugBytecode = false;
  bool debugLexer = false;
  bool debugParser = false;
  bool debugAst = false;
  bool debugEmitter = false;
  bool traceExecution = false;
  bool optimizeBytecode = false; // run the CFG optimization pipeline
  bool stopOnError = false;
  bool leanMinimalStartup = false;
  bool headlessMode = false;
  bool pureStdlib = false;
  std::string self_hosted_modules_path;
  compiler::VMConfig vmConfig;
  host::ServiceFilter serviceIncludes;
  host::ServiceFilter serviceExcludes;
};

class HavelEngine {
public:
  explicit HavelEngine(const EngineConfig &config = {}) : config_(config) {}

  ~HavelEngine() { shutdown(); }

  HavelEngine(const HavelEngine &) = delete;
  HavelEngine &operator=(const HavelEngine &) = delete;

  void initializeMinimal() {
    io_holder_ = std::make_shared<IO>();
    if (config_.headlessMode) {
      io_holder_->SetHeadlessMode(true);
      DisplayManager::SetHeadlessMode(true);
      ::setenv("HAVEL_HEADLESS", "1", 1);
    }
    hotkeyManager_ = std::make_shared<HotkeyManager>(io_holder_);
    if (!config_.headlessMode) {
      windowManager_ = std::make_shared<WindowManager>();
    }
    if (!config_.headlessMode) {
      brightnessManager_ = std::make_shared<BrightnessManager>();
    }
    automationManager_ = std::make_shared<automation::AutomationManager>(io_holder_);
    auto hostAPI = std::make_shared<HostAPI>(
        io_holder_.get(), hotkeyManager_.get(), Configs::Get(), windowManager_.get(), nullptr,
        nullptr, nullptr, nullptr, nullptr, automationManager_.get(), nullptr, nullptr, nullptr,
        config_.headlessMode ? nullptr : brightnessManager_.get());
    initializeFull(hostAPI, config_.leanMinimalStartup);
  }

  void initializeFull(std::shared_ptr<IHostAPI> hostAPI, bool leanStartup = false) {
    if (initialized_)
      return;
    auto t0 = havel::startup_now();

    host::ServiceRegistry::instance().clear();
    initializeServiceRegistry(hostAPI, config_.serviceIncludes, config_.serviceExcludes,
                              config_.headlessMode);
    auto t = havel::startup_now();
    havel::startup_timing_report("service-registry", t0);

    hostContext_ = std::make_unique<HostContext>(createHostContext(hostAPI));
    havel::startup_timing_report("host-context", t);
    t = havel::startup_now();

    vm_ = std::make_shared<compiler::VM>(*hostContext_, config_.vmConfig);
    if (!config_.self_hosted_modules_path.empty()) {
      vm_->setSelfHostedModulesPath(config_.self_hosted_modules_path);
    }
    vm_->setHeadlessMode(config_.headlessMode);
    if (config_.traceExecution) {
      vm_->setTraceExecution(true);
    }
    hostContext_->vm = vm_.get();
    hostContext_->request_auto_reload = [this](bool on) { setAutoReload(on); };
    hostContext_->auto_reload_state = [this]() { return isAutoReload(); };
    hostAPI->SetVM(vm_.get());
    vm_->registerDefaultHostGlobals(); // Ensure host functions are in globals
    // Register traceBytecode as a host function so it's always available for self-hosted compiler
    vm_->registerHostFunction(
        "traceBytecode", [](const std::vector<havel::core::Value> &args) -> havel::core::Value {
          if (args.empty())
            return havel::core::Value::makeNull();
          std::string msg = args[0].toString();
          ::havel::debug("[traceBytecode] " + msg);
          return havel::core::Value::makeNull();
        });
    havel::startup_timing_report("vm-create", t);
    t = havel::startup_now();

    // Set up scheduler for goroutine/thread support
    vm_->setScheduler(&compiler::Scheduler::instance());

    // Set up yield callback so goroutines run during main script execution
    vm_->setYieldCallback([this]() { processGoroutinesInline(); });

    // Apply VMConfig scheduler settings
    compiler::Scheduler::instance().setDefaultTickInstructions(
        config_.vmConfig.goroutine_tick_instructions,
        config_.vmConfig.goroutine_hotkey_tick_instructions);

#ifdef HAVEL_ENABLE_LLVM
    const bool wantJIT =
        config_.vmConfig.tiering_enabled || Configs::Get().Get<bool>("Compiler.JIT", true);
    if (wantJIT) {
      vm_->setHotFunctionCallback([](const compiler::BytecodeFunction &func) {
        // JIT compilation will be handled by the VM's tiering system
      });
      auto *existingJIT = vm_->getJITCompiler();
      if (!existingJIT) {
        vm_->setJITCompiler(std::make_unique<compiler::BytecodeOrcJIT>());
        existingJIT = vm_->getJITCompiler();
        // Backend abstraction boundary (TODO #18): engine-side
        // access goes through CompilerBackend; the VM keeps single
        // ownership of the legacy JITCompiler for its tiering hooks.
        backend_ = std::make_unique<compiler::JITCompilerBackend>(existingJIT);
      }
      vm_->setHotTraceCallback([existingJIT](const compiler::BytecodeFunction &func,
                                             uint32_t start_ip, uint64_t hot_count) {
        if (existingJIT) {
          existingJIT->compileTrace(func, start_ip, hot_count);
        }
      });
      existingJIT->setDebugMode(Configs::Get().Get<bool>("Compiler.DebugJIT", false));
      existingJIT->setDumpAsmToFile(Configs::Get().Get<bool>("Compiler.OutputAsm", false));
      existingJIT->setDumpIR(Configs::Get().Get<bool>("Compiler.DumpIR", false));
      existingJIT->setShowWarnings(Configs::Get().Get<bool>("Compiler.JITWarnings", true));
    }
#endif

    modules_ = havel::createModules(*hostContext_);
    hostContext_->modules = modules_.get();
    havel::startup_timing_report("modules-create", t);
    t = havel::startup_now();

    // Set stdlib path BEFORE registration so pure-Havel stdlib modules
    // (type.hv, etc.) can be found by loadModule during init.
    {
      std::string stdlibPath;
      const char *envStdlib = std::getenv("HAVEL_STDLIB");
      if (envStdlib && envStdlib[0] != '\0') {
        stdlibPath = envStdlib;
      } else {
        // The stdlib path is <modules>/std, matching Havel.cpp and
        // HavelLauncher.cpp. install_paths::stdlibRoot() returns the
        // modules ROOT, which leaves resolve()'s step-4 direct file miss
        // and falls into the stdlibPath_ SUBDIRECTORY WALK - and that
        // walk is in readdir order, so a name present in two subdirs
        // resolves by directory-creation history, not priority.
        // Observed: 'use process' (from modules/app/window.hv) resolved
        // to modules/core/process.hv on havel-stable but
        // modules/std/process.hv on main, purely because the two trees'
        // /modules readdir 'core' before 'std' in one and after in the
        // other. core/process.hv then failed to parse. Pointing at
        // modules/std makes step 4 hit the intended file first.
        stdlibPath = install_paths::stdlibRoot();
        if (!stdlibPath.empty()) {
          stdlibPath += "/std";
        } else {
          auto exePath = Env::executable();
          if (!exePath.empty()) {
            stdlibPath =
                (std::filesystem::path(exePath).parent_path() / ".." / "modules" / "std").string();
          } else {
            stdlibPath = "./modules/std";
          }
        }
      }
      vm_->moduleLoader().setStdlibPath(stdlibPath);
    }

    // HAVEL_MODULE_PATH: extra module search paths, colon-separated.
    //
    // Added BEFORE the built-in roots below, because the loader scans its
    // search paths in insertion order and takes the first match: a user's
    // mymod.hv in $HAVEL_MODULE_PATH shadows an identically named module in
    // the installed stdlib rather than the reverse. Same rule Havel::initialize
    // uses, so `havel run` and the app entry point agree.
    //
    // Entries are canonicalised when they resolve and used verbatim when they
    // do not, so a path created after startup still works.
    if (const char *envModulePath = std::getenv("HAVEL_MODULE_PATH")) {
      std::stringstream mp(envModulePath);
      std::string entry;
      while (std::getline(mp, entry, ':')) {
        if (entry.empty()) continue;
        std::error_code ec;
        auto canonical = std::filesystem::weakly_canonical(entry, ec);
        vm_->moduleLoader().addSearchPath(ec ? entry : canonical.string());
      }
    }

    // Add module search paths so `use "lexer"` etc. resolve at runtime.
    // Resolves the source-tree layout (<exe>/../modules) and, when that is
    // absent, the system-install layout (<prefix>/share/havel/modules).
    if (auto canonicalRoot = install_paths::modulesRoot(); !canonicalRoot.empty()) {
      auto rootStr = canonicalRoot.string();
      vm_->moduleLoader().addSearchPath(rootStr + "/lang");
      vm_->moduleLoader().addSearchPath(rootStr + "/std");
      vm_->moduleLoader().addSearchPath(rootStr + "/app");
      vm_->moduleLoader().addSearchPath(rootStr);
      vm_->moduleLoader().addModuleSoPath(rootStr);
    }

    // Add system bytecode cache directory for precompiled stdlib modules
    // (installed to share/havel/modules by the release build).
    if (auto bcRoot = install_paths::bytecodeRoot(); !bcRoot.empty()) {
      vm_->moduleLoader().addCacheDir(bcRoot.string());
    }

    // Add system module plugin directory for havel_mod_<name>.so plugins
    // (installed to lib/havel/modules by the release build).
    if (auto mpRoot = install_paths::modulePluginRoot(); !mpRoot.empty()) {
      vm_->moduleLoader().addModuleSoPath(mpRoot.string());
    }

    // Add build directory's modules folder for development builds
    // (e.g., build-debug/modules/havel_mod_<name>.so)
    {
      const auto exePath = Env::executable();
      if (!exePath.empty()) {
        auto siblingModulesDir = std::filesystem::path(exePath).parent_path() / "modules";
        std::error_code ec;
        if (std::filesystem::exists(siblingModulesDir, ec)) {
          auto canonical = std::filesystem::canonical(siblingModulesDir, ec);
          if (!ec) {
            vm_->moduleLoader().addModuleSoPath(canonical.string());
          }
        }
      }
    }

    vm_->suspendGC();
    if (leanStartup) {
      if (config_.pureStdlib) {
        havel::registerPureStdLib(*vm_);
        havel::startup_timing_report("stdlib-register-pure", t);
        t = havel::startup_now();
#if !defined(HAVEL_PURE_VM) && !defined(ENABLE_MODULE_PLUGINS)
        {
          compiler::VMApi ffiApi(*vm_);
          modules::ffi::registerFFIModule(ffiApi);
        }
        havel::startup_timing_report("ffi-register", t);
        t = havel::startup_now();
#endif
      } else {
        havel::registerCoreStdLib(*vm_);
        havel::startup_timing_report("stdlib-register-core", t);
        t = havel::startup_now();
      }
    }
    // Always ensure bytecodeBuilder is available for self-hosted compilation
    if (!vm_->isLazyModuleRegistered("bytecodeBuilder")) {
      vm_->registerLazyModule("bytecodeBuilder",
                              [](compiler::VMApi &a) { stdlib::registerBytecodeBuilderModule(a); },
                              {"bc"});
    }
    vm_->resumeGC();
    // Ensure debug module is available for self-hosted compiler (traceBytecode)
    try {
      vm_->loadModule("debug");
    } catch (const std::exception &e) {
      warning("Failed to load debug module: {}", e.what());
    }
    modules_->install(leanStartup ? havel::InstallProfile::Core : havel::InstallProfile::Full,
                      !leanStartup);
    havel::startup_timing_report("modules-install", t);
    t = havel::startup_now();

    // The key table lives in modules/app/kymap.hv. Load it now: the VM is
    // built, modules are installed, and we are still on the startup thread,
    // so the rows can be snapshotted into plain C++ maps. Later lookups
    // (KeyMap::EvdevToString runs on the IO event thread) are then lock-free
    // reads that never touch the VM.
    havel::loadKeyMapFromHavelModule(*vm_);

    // NOTE: Modules::install() already flushes options_.host_functions
    // onto the same VM (hostContext_->vm === vm_) before returning, so
    // the names are registered here. An extra registerHostFunction loop
    // that used to sit at this point was removed - it contributed one
    // extra duplicate-registration pass over every bridge-provided name.

    // Re-register channel prototype methods.
    // registerDefaultPrototypes() runs during HavelEngine::initializeFull
    // (line 81 above) BEFORE Modules::install() populates the
    // channel_new/channel_send/etc. host functions. As a result,
    // registerPrototypeMethodByName("channel","send","channel.send")
    // looks up "channel.send" in host_function_names_, fails to find
    // it, and falls back to index 0 - meaning ch.send(v) would
    // dispatch to host_function_names_[0] ("print" or "type"), not
    // to channel.send.
    //
    // After the registerHostFunction loop above, channel.send/
    // channel.receive/channel.close are in host_function_names_ with
    // valid indices. Re-registering here writes the correct indices
    // into prototypes_["channel"], overriding the stale idx-0 entries.
    vm_->registerPrototypeMethodByName("channel", "send", "channel.send");
    vm_->registerPrototypeMethodByName("channel", "receive", "channel.receive");
    vm_->registerPrototypeMethodByName("channel", "close", "channel.close");

    vm_->setTimerCheckFunction([this]() { modules_->checkTimers(); });

    if (hostContext_->eventQueue) {
      vm_->setEventQueue(hostContext_->eventQueue);
      hostContext_->eventQueue->onEvent(
          compiler::EventType::TIMER_FIRE, [this](const compiler::Event &event) {
            auto *payload = static_cast<compiler::TimerFirePayload *>(event.ptr);
            if (!payload)
              return;
            compiler::TimerFirePayload fire = *payload;
            bool is_timeout = (event.data1 == 1);
            delete payload;
            if (!vm_)
              return;
            compiler::VM *vm_raw = vm_.get();
            try {
              // Drop callbacks for intervals stopped / timeouts cancelled
              // after their TIMER_FIRE event was queued. This handler WINS
              // the onEvent slot in every HavelEngine-based mode (it is
              // registered AFTER vm_->setEventQueue, overwriting the VM's
              // own handler), so the c5ccbf0f timer_id guard in
              // executePendingTimerCallbacks never runs here — without
              // this check, queued fires executed their bodies after the
              // script's stop()/cancel() had returned ("says interval
              // stopped, but interval didnt stop"). The heap objects
              // survive until GC sweeps them; their flags are the
              // authoritative cancellation signal.
              if (!is_timeout) {
                // interval fire: payload.timer_id is the IntervalRef id
                // (both fromClosure and fromCallbackId interval
                // producers set it to the interval id)
                auto *interval = vm_raw->getHeap().interval(fire.timer_id);
                if (!interval || !interval->isRunning()) {
                  ::havel::debug("[HavelEngine] dropping TIMER_FIRE for "
                                 "stopped/removed interval id={}",
                                 fire.timer_id);
                  return;
                }
              } else {
                auto *timeout = vm_raw->getHeap().timeout(fire.timer_id);
                if (!timeout || timeout->isCancelled()) {
                  ::havel::debug("[HavelEngine] dropping TIMER_FIRE for "
                                 "cancelled/removed timeout id={}",
                                 fire.timer_id);
                  return;
                }
              }
              // Per-callback work bound. When no total budget is
              // configured (max_instructions_ == 0, the production-daemon
              // default), a timer body could loop forever and wedge the
              // whole pump — proven 2026-12-03: an interval body with an
              // infinite loop hung the process (RC=124). Arm a default of
              // 50M instructions for the callback scope (matching hvtest's
              // default), restore after. When a limit IS configured
              // (hvtest), leave it alone.
              const uint64_t saved_max = vm_raw->maxInstructions();
              const bool budget_owner = (saved_max == 0);
              if (budget_owner) {
                vm_raw->setMaxInstructions(50000000ULL);
              }
              struct BudgetRestore {
                compiler::VM *vm;
                uint64_t saved;
                bool own;
                ~BudgetRestore() {
                  if (own) {
                    vm->setMaxInstructions(saved);
                  }
                }
              } budget_restore{vm_raw, saved_max, budget_owner};
              compiler::Value result = fire.has_callback_id
                                           ? vm_->invokeCallback(fire.callback_id, {})
                                           : vm_->callFunction(fire.closure, {});
              uint32_t timer_id = fire.timer_id;
              if (is_timeout) {
                vm_->addTimeoutResult(timer_id, result);
              } else {
                vm_->addIntervalResult(timer_id, result);
              }
            } catch (const std::exception &e) {
              ::havel::error("[HavelEngine] Timer callback exception: {}", e.what());
            }
            // The body has finished (or failed): release the interval's
            // in-flight flag so it can schedule its next fire. A body that
            // throws still counts as a completed fire - otherwise the
            // interval would never run again after its first failure.
            if (fire.in_flight) {
              fire.in_flight->store(false, std::memory_order_release);
            }
          });

      hostContext_->eventQueue->onEvent(compiler::EventType::FILE_READY,
                                        [this](const compiler::Event &event) {
                                          // Auto-reload: the watched script file changed. Queue the
                                          // reload - processGoroutines runs it OUTSIDE any fiber
                                          // context.
                                          (void)event;
                                          reload_pending_.store(true);
                                        });
    }

    // Wire watcher registry for reactive when blocks
    watcher_registry_ = std::make_unique<compiler::WatcherRegistry>();
    vm_->setWatcherRegistry(watcher_registry_.get());
    havel::startup_timing_report("watcher-registry", t);

    // Native event sources (architecture: the host supplies event
    // sources; the core runtime and the language see none of their
    // mechanics). Sources publish into the EventRuntime; the VM pump
    // dispatches. Created here, wired into the HostContext so the
    // EventBridge's subscriptions can start them.
    file_watcher_ = std::make_unique<compiler::FileWatcher>();
    window_event_source_ = std::make_unique<compiler::WindowEventSource>();
    if (hostContext_) {
      const_cast<HostContext &>(*hostContext_).fileWatcher = file_watcher_.get();
      const_cast<HostContext &>(*hostContext_).windowEventSource = window_event_source_.get();
    }
    havel::startup_timing_report("event-sources", t);

    // Synchronous reactive when evaluation: STORE_GLOBAL commits the new
    // value then calls emitVariableChanged, which invokes this callback
    // before queueing a VAR_CHANGED event. Evaluating the watcher here
    // sees the actual post-store globals, so false->true edges fire even
    // in headless runs where the event queue is only drained after the
    // main goroutine returns (events would otherwise see a stale value).
    //
    // The conditional-hotkey re-eval arm (forEachConditionalHotkey +
    // callFunctionSync) must NOT run synchronously when emitVariableChanged
    // is itself fired from inside a goroutine's dispatch loop: doing so
    // nests a recursive VM dispatch (callFunctionSync) inside an active
    // goroutine frame, and the condition-callback's bytecode dispatch
    // crosses deepWrapModuleFunctions + FFI. This combination wedges the
    // self-hosted pipeline: the goroutine's window.active() FFI call never
    // returns, and the next tick's pickNext returns the already-running
    // fiber again, producing the apparent "hang after tick=1".
    // The fix is to queue var_names produced from inside a goroutine frame
    // and process them in processGoroutines (outside any fiber context).
    vm_->setOnVarChangedSync([this](const std::string &var_name) {
      if (!watcher_registry_ || !vm_)
        return;
      std::vector<compiler::Fiber *> firedBodies;
      auto fired = watcher_registry_->onVariableChanged(
          var_name,
          [this](compiler::WatcherRegistry::WatcherId wid) -> bool {
            const auto *w = watcher_registry_->getWatcher(wid);
            if (!w)
              return false;
            const compiler::BytecodeChunk *saved_chunk = nullptr;
            bool set_chunk = false;
            if (w->condition_chunk) {
              saved_chunk = vm_->getCurrentChunk();
              vm_->setCurrentChunkPublic(w->condition_chunk);
              set_chunk = true;
            }
            auto tracker = std::make_shared<compiler::DependencyTracker>();
            compiler::DependencyTrackerScope scope(tracker);
            bool result = vm_->evaluateConditionBytecode(w->condition_func_id, w->condition_ip);
            if (set_chunk)
              vm_->setCurrentChunkPublic(saved_chunk);
            auto newDeps = tracker->getGlobalDependencies();
            auto fieldDeps = tracker->getFieldDependencies();
            newDeps.insert(fieldDeps.begin(), fieldDeps.end());
            // Union-merge (see Havel.cpp when site): keep previously-
            // tracked deps so short-circuited branches' globals keep
            // triggering re-evals.
            watcher_registry_->mergeDependencies(wid, newDeps);
            return result;
          },
          [this](uint32_t cleanup_func_id, uint32_t) {
            try {
              compiler::Value cleanup_func = compiler::Value::makeFunctionObjId(cleanup_func_id);
              vm_->call(cleanup_func, {});
            } catch (...) {
            }
          });
      firedBodies.assign(fired.begin(), fired.end());
      // Conditional-hotkey re-eval: defer to scheduler tick when we're
      // inside a goroutine's dispatch loop, run inline otherwise.
      // Synchronous re-eval from inside a goroutine frame nests a
      // recursive VM dispatch (callFunctionSync) inside the active
      // goroutine's frame, which corrupts FFI/VM state (e.g.
      // window.active() never returns). Drain after suspension.
      //
      // deferral must also fire when deepWrapModuleFunctions is mid-
      // frame: synchronous re-eval would cross the still-being-wrapped
      // module host wrapper FFI and wedge similarly.
      // Conditional-hotkey re-eval: defer when synchronous re-eval would
      // wedge an active goroutine dispatch frame. Two unsafe cases:
      //   1. deepWrapModuleFunctions is mid-frame: the cond callback's
      //      callFunctionSync may cross the still-being-wrapped module
      //      host wrapper FFI and wedge.
      //   2. A goroutine fiber is mid-dispatch: same risk in spirit;
      //      callFunctionSync nested inside the active dispatch may
      //      wedge the host function's FFI (e.g. window.active() never
      //      returns).
      // Defer to pending_var_changes_ for the next processGoroutines
      // tick drain.
      if (vm_->hasCurrentExecutingFiber() || vm_->deep_wrap_module_functions_depth_.load() > 0) {
        std::lock_guard<std::mutex> lk(pending_var_changes_mutex_);
        pending_var_changes_.push_back(var_name);
      } else {
        reevalConditionalHotkeys(var_name);
      }

      // When-branch bodies run last: an exit branch observes the
      // grab/enabled state the re-eval above just applied. In the deferred
      // branch the flip lands at the next processGoroutines drain; the
      // bodies then still see the pre-drain state - that case cannot
      // re-eval synchronously without wedging the active dispatch frame
      // (see the comment above). processSignalBindings keeps its
      // historical position relative to the bodies.
      for (auto *fiber : firedBodies) {
        if (!fiber)
          continue;
        try {
          uint32_t prev_when_watcher = vm_->current_when_watcher_id_;
          vm_->current_when_watcher_id_ = fiber->watcher_id;
          compiler::Value body_func =
              compiler::Value::makeFunctionObjId(fiber->current_function_id);
          vm_->call(body_func, {});
          vm_->current_when_watcher_id_ = prev_when_watcher;
        } catch (...) {
        }
      }
      vm_->processSignalBindings(var_name);
    });

    // Wire a drain into the VM so host getters (e.g. Hotkey.grab) that
    // read state derived from conditional-hotkey re-eval flush any
    // pending var changes before reading. Without this, scripts that
    // mutate a global followed by reading hotkey.grab in the same tick
    // (no yield/sleep between them) read stale grab state, since
    // pending_var_changes_ is otherwise only drained at top of
    // processGoroutines loop.
    vm_->setDrainConditionalHotkeyPendingFn([this]() {
      // Re-entrancy guard: if a re-eval is already in flight on this
      // thread (e.g. setGrab triggered by drain itself), don't recurse.
      static thread_local bool in_drain = false;
      if (in_drain)
        return;
      in_drain = true;
      struct Guard {
        bool *p;
        ~Guard() { *p = false; }
      } _g{&in_drain};
      drainPendingVarChanges();
    });

    havel::startup_timing_report("HavelEngine::initializeFull TOTAL", t0);
    initialized_ = true;
  }

  // Re-evaluate every conditional hotkey whose dep set contains var_name
  // (or whose dep set is empty: an empty set matches any change, including
  // the very first eval after registration where deps haven't been
  // recorded yet). Runs synchronously; caller must NOT be inside a
  // goroutine's dispatch loop (use pending_var_changes_ to defer instead).
  void reevalConditionalHotkeys(const std::string &var_name) {
    auto *sched = vm_ ? vm_->getScheduler() : nullptr;
    if (!sched)
      return;
    struct HotkeyAction {
      std::string hotkeyId;
      std::string alias;
      int osId;
      bool grab;
    };
    std::vector<HotkeyAction> pendingActions;
    // Re-entry guard: emit→eval→emit cycles can stack when a condition
    // callback mutates a dep variable. thread_local so concurrent
    // reeval from distinct goroutine dispatch threads don't interfere.
    static thread_local int depth = 0;
    if (depth > 0)
      return;
    depth++;
    struct Gd__ {
      ~Gd__() { depth--; }
    } _gd_;
    sched->forEachConditionalHotkey(
        [this, &var_name, &pendingActions](compiler::Scheduler::Goroutine *g) {
          if (!g)
            return;
          if (g->state != compiler::Scheduler::GoroutineState::Suspended ||
              g->suspension_reason.load(std::memory_order_acquire) !=
                  compiler::Scheduler::SuspensionReason::HotkeyWait)
            return;
          // "__active_window__" (focus-transition sentinel, see
          // Havel::startPeriodicTimer): window-reading conditions record
          // only the static "window" namespace global, so the sentinel
          // matches ALL conditional hotkeys and the live eval decides.
          if (var_name != "__active_window__" &&
              !g->hotkey_condition_deps.empty() &&
              g->hotkey_condition_deps.count(var_name) == 0)
            return;
          auto condVal = vm_->externalRootValue(g->hotkey_condition_callback_id);
          if (!condVal)
            return;
          auto tracker = std::make_shared<compiler::DependencyTracker>();
          compiler::DependencyTrackerScope scope(tracker);
          bool conditionMet = false;
          try {
            compiler::Value result = vm_->callFunctionSync(*condVal, {});
            conditionMet = vm_->toBool(result);
          } catch (...) {
          }
          auto newDeps = tracker->getGlobalDependencies();
          auto fieldDeps = tracker->getFieldDependencies();
          newDeps.insert(fieldDeps.begin(), fieldDeps.end());
          g->hotkey_condition_deps.insert(newDeps.begin(), newDeps.end());
          bool prev = g->hotkey_condition_last_result;
          g->hotkey_condition_last_result = conditionMet;
          if (prev == conditionMet)
            return;
          pendingActions.push_back(
              {g->hotkey_id, g->hotkey_condition_alias, g->hotkey_os_id, conditionMet});
        });
    for (auto &act : pendingActions) {
      auto *hm = vm_->hostContext() ? vm_->hostContext()->hotkeyManager : nullptr;
      // Id-based: aliases are shared between duplicate registrations of
      // the same key, so alias lookup would update the wrong hotkey.
      if (hm) {
        if (act.osId > 0)
          hm->SetHotkeyGrabById(act.osId, act.grab);
        else if (!act.alias.empty())
          hm->SetHotkeyGrab(act.alias, act.grab);
      }
      if (!act.hotkeyId.empty()) {
        ::havel::stdlib::HotkeyModule::setGrabById(*vm_, act.hotkeyId, act.grab);
      } else if (!act.alias.empty()) {
        ::havel::stdlib::HotkeyModule::setGrab(*vm_, act.alias, act.grab);
      }
    }
  }

  // Drain var_names queued from inside goroutine frames. Dedupes so a
  // batch of ARRAY_PUSH ops from the same window.active() call only
  // triggers one re-eval pass per unique var_name. Must be called from
  // processGoroutines (outside any fiber context).
  // Dedup is safe: reevalConditionalHotkeys reads live globals, so a
  // variable that changed multiple times during the queue accrual (mode=gaming
  // then mode=default) is re-evaluated once with the final state.
  // The Hotkey prototype's __get_<field> interceptor (OBJECT_GET) also
  // calls vm.drainConditionalHotkeyPending() when bare reads occur
  // mid-tick (e.g. `hk.grab` inside a goroutine), so grab reads don't
  // depend on reaching the tick-end drain.
  void drainPendingVarChanges() {
    std::vector<std::string> batch;
    {
      std::lock_guard<std::mutex> lk(pending_var_changes_mutex_);
      batch.swap(pending_var_changes_);
    }
    if (batch.empty())
      return;
    std::unordered_set<std::string> seen;
    seen.reserve(batch.size() * 2);
    for (auto &name : batch) {
      if (seen.insert(name).second) {
        reevalConditionalHotkeys(name);
      }
    }
  }

  compiler::Value execute(const std::string &source, const std::string &entryPoint = "__main__",
                          const std::string &compileUnitName = "unit",
                          bool strictSemantics = true) {
    if (!initialized_) {
      throw std::runtime_error("HavelEngine not initialized");
    }

    compiler::PipelineOptions options = modules_->options();
    options.compile_unit_name = compileUnitName;
    options.vm_override = vm_.get();
    options.strictSemantics = strictSemantics;
    for (const auto &[name, fn] : vm_->getHostFunctions()) {
      options.host_functions[name] = fn;
    }
    options.debugBytecode = config_.debugBytecode;
    options.debugEmitter = config_.debugEmitter;
    options.traceExecution = config_.traceExecution;
    options.optimizeBytecode = config_.optimizeBytecode;
    if (config_.vmConfig.max_instructions > 0 && options.max_instructions == 0) {
      options.max_instructions = config_.vmConfig.max_instructions;
    }

    // Compile to bytecode chunk (without executing). The compile goes through
    // the compiler hook rather than compileToBytecodeChunk directly: this
    // header is runtime, and a runtime-only embedder has no compiler
    // archive to link against. The engine keeps running the VM itself
    // (storeMainChunk + spawnGoroutine), so it wants a chunk, not a
    // pipeline result.
    auto compiled = compiler::ModuleCompilerHook::instance().compileSource(
        source, compiler::SourceCompileMode::FullPipeline, &options);
    if (compiled.status != compiler::SourceCompileStatus::Ok) {
      throw std::runtime_error("Compilation failed: " +
                               (compiled.error.empty()
                                    ? std::string("no compiler available in this runtime")
                                    : compiled.error));
    }
    if (!compiled.chunk) {
      throw std::runtime_error("Compilation returned null chunk");
    }

    // Store chunk in VM
    auto shared_chunk = std::shared_ptr<compiler::BytecodeChunk>(std::move(compiled.chunk));
    vm_->storeMainChunk(shared_chunk);

    // Spawn the entry function as a goroutine
    auto *entryFunc = vm_->getMainChunk()->getFunction(entryPoint);
    if (!entryFunc) {
      throw std::runtime_error("Entry function not found: " + entryPoint);
    }
    uint32_t funcIndex = vm_->getMainChunk()->getFunctionIndex(entryFunc);
    compiler::Value entryCallable = compiler::Value::makeFunctionObjId(funcIndex);

    // Lifecycle hook: `on start { }` runs once at script load, before
    // the entry function. `on reload { }` bodies are compiled as
    // __on_reload__ and await the reload path.
    if (auto *onStartFn = vm_->getMainChunk()->getFunction("__on_start__")) {
      uint32_t onStartIndex = vm_->getMainChunk()->getFunctionIndex(onStartFn);
      vm_->callFunctionSync(compiler::Value::makeFunctionObjId(onStartIndex), {});
    }

    // Remember for auto-reload: the watcher polls this file, and
    // reloadScript() re-compiles this source.
    reload_source_ = source;
    reload_compile_unit_ = compileUnitName;
    {
      namespace fs = std::filesystem;
      std::string name = compileUnitName;
      auto plusPos = name.find(" + ");
      if (plusPos != std::string::npos)
        name = name.substr(0, plusPos);
      fs::path p(name);
      if (p.is_absolute() && fs::exists(p)) {
        reload_watch_path_ = fs::weakly_canonical(p).string();
      } else if (!p.is_absolute()) {
        fs::path resolved = fs::current_path() / p;
        if (fs::exists(resolved)) {
          reload_watch_path_ = fs::weakly_canonical(resolved).string();
        }
      }
    }
    // If auto-reload was requested before any script ran, start the
    // watcher now that a path is known.
    if (auto_reload_enabled_.load() && !reload_watch_path_.empty()) {
      startReloadWatcher();
    }

    vm_->spawnGoroutine(entryCallable, {});

    // Set the script directory for relative imports
    if (!compileUnitName.empty() && compileUnitName != "unit" && compileUnitName != "script") {
      namespace fs = std::filesystem;
      std::string name = compileUnitName;
      auto plusPos = name.find(" + ");
      if (plusPos != std::string::npos)
        name = name.substr(0, plusPos);
      fs::path p(name);
      if (p.is_absolute() && fs::exists(p)) {
        vm_->setCurrentScriptDir(fs::canonical(p).parent_path().string());
      } else if (!p.is_absolute()) {
        fs::path resolved = fs::current_path() / p;
        if (fs::exists(resolved)) {
          vm_->setCurrentScriptDir(fs::canonical(resolved).parent_path().string());
        }
      }
    }

    // Process all goroutines until they're done. An uncaught script error
    // escaping a goroutine is converted here (see
    // convertUncaughtScriptError) so it cannot run past the launcher's
    // std::exception boundary into std::terminate.
    try {
      processGoroutines();
    } catch (const compiler::ScriptError &e) {
      convertUncaughtScriptError(e);
    } catch (const compiler::ScriptThrow &t) {
      convertUncaughtScriptError(t);
    }

    // Return the script result from the VM stack (if any)
    if (vm_->getStackSizePublic() > 0) {
      return vm_->popStackPublic();
    }
    return compiler::Value::makeNull();
  }

  // Compile and run the entry function synchronously (not as a goroutine).
  // Does NOT call processGoroutines() - caller is responsible for driving the scheduler.
  // Useful for running a launcher script that spawns user script goroutines,
  // then driving those goroutines via an external event loop.
  compiler::Value compileAndRunMainSync(const std::string &source,
                                        const std::string &entryPoint = "__main__",
                                        const std::string &compileUnitName = "unit",
                                        bool strictSemantics = true) {
    if (!initialized_) {
      throw std::runtime_error("HavelEngine not initialized");
    }

    compiler::PipelineOptions options = modules_->options();
    options.compile_unit_name = compileUnitName;
    options.vm_override = vm_.get();
    options.strictSemantics = strictSemantics;
    for (const auto &[name, fn] : vm_->getHostFunctions()) {
      options.host_functions[name] = fn;
    }
    options.debugBytecode = config_.debugBytecode;
    options.debugEmitter = config_.debugEmitter;
    options.optimizeBytecode = config_.optimizeBytecode;
    if (config_.vmConfig.max_instructions > 0 && options.max_instructions == 0) {
      options.max_instructions = config_.vmConfig.max_instructions;
    }

    // Compile to bytecode chunk, through the compiler hook (see execute()).
    auto compiled = compiler::ModuleCompilerHook::instance().compileSource(
        source, compiler::SourceCompileMode::FullPipeline, &options);
    if (compiled.status != compiler::SourceCompileStatus::Ok) {
      throw std::runtime_error("Compilation failed: " +
                               (compiled.error.empty()
                                    ? std::string("no compiler available in this runtime")
                                    : compiled.error));
    }
    if (!compiled.chunk) {
      throw std::runtime_error("Compilation returned null chunk");
    }

    // Store chunk in VM
    auto shared_chunk = std::shared_ptr<compiler::BytecodeChunk>(std::move(compiled.chunk));
    vm_->storeMainChunk(shared_chunk);

    // Get the entry function and call it SYNCHRONOUSLY (not as goroutine)
    auto *entryFunc = vm_->getMainChunk()->getFunction(entryPoint);
    if (!entryFunc) {
      throw std::runtime_error("Entry function not found: " + entryPoint);
    }
    uint32_t funcIndex = vm_->getMainChunk()->getFunctionIndex(entryFunc);
    compiler::Value entryCallable = compiler::Value::makeFunctionObjId(funcIndex);

    // Set the script directory for relative imports
    if (!compileUnitName.empty() && compileUnitName != "unit" && compileUnitName != "script") {
      namespace fs = std::filesystem;
      std::string name = compileUnitName;
      auto plusPos = name.find(" + ");
      if (plusPos != std::string::npos)
        name = name.substr(0, plusPos);
      fs::path p(name);
      if (p.is_absolute() && fs::exists(p)) {
        vm_->setCurrentScriptDir(fs::canonical(p).parent_path().string());
      } else if (!p.is_absolute()) {
        fs::path resolved = fs::current_path() / p;
        if (fs::exists(resolved)) {
          vm_->setCurrentScriptDir(fs::canonical(resolved).parent_path().string());
        }
      }
    }

    // Lifecycle hook: `on start { }` runs once at script load, before
    // the entry function. `on reload { }` bodies are compiled as
    // __on_reload__ and await the reload path.
    if (auto *onStartFn = vm_->getMainChunk()->getFunction("__on_start__")) {
      uint32_t onStartIndex = vm_->getMainChunk()->getFunctionIndex(onStartFn);
      vm_->callFunctionSync(compiler::Value::makeFunctionObjId(onStartIndex), {});
    } else {
    }

    // Call the entry function synchronously - it may spawn goroutines via host functions
    compiler::Value result = vm_->callFunctionSync(entryCallable, {});
    // NOTE: Does NOT call processGoroutines(). Caller must drive the scheduler
    // (e.g., via tickGoroutines() in an event loop) to run spawned goroutines.
    return result;
  }

  // Load and execute pre-compiled bytecode file (.hvc)
  // This avoids recompiling the launcher from source on every invocation.
  // Spawns the entry function as a goroutine and runs processGoroutines(),
  // matching the behavior of execute() for the native pipeline.
  void executeBytecode(const std::string &hvcPath, const std::string &entryPoint = "__main__",
                       const std::string &compileUnitName = "unit",
                       const std::vector<std::string> &appArgs = {},
                       bool processGoroutinesAfter = true) {
    if (!initialized_) {
      throw std::runtime_error("HavelEngine not initialized");
    }

    // Read and deserialize bytecode
    std::ifstream file(hvcPath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
      throw std::runtime_error("Cannot open bytecode file: " + hvcPath);
    }
    std::streamsize size = file.tellg();
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> buffer(size);
    if (!file.read(reinterpret_cast<char *>(buffer.data()), size)) {
      throw std::runtime_error("Failed to read bytecode file: " + hvcPath);
    }

    compiler::ValueSerializer serializer;
    auto chunk_opt = serializer.deserializeChunk(buffer);
    if (!chunk_opt) {
      throw std::runtime_error("Failed to deserialize bytecode: " + hvcPath);
    }

    // Store chunk in VM
    auto shared_chunk = std::make_shared<compiler::BytecodeChunk>(std::move(*chunk_opt));
    vm_->storeMainChunk(shared_chunk);

    // Get the entry function and spawn as goroutine
    auto *entryFunc = vm_->getMainChunk()->getFunction(entryPoint);
    if (!entryFunc) {
      throw std::runtime_error("Entry function not found: " + entryPoint);
    }
    uint32_t funcIndex = vm_->getMainChunk()->getFunctionIndex(entryFunc);
    compiler::Value entryCallable = compiler::Value::makeFunctionObjId(funcIndex);

    // Set the script directory for relative imports
    if (!compileUnitName.empty() && compileUnitName != "unit" && compileUnitName != "script") {
      namespace fs = std::filesystem;
      std::string name = compileUnitName;
      auto plusPos = name.find(" + ");
      if (plusPos != std::string::npos)
        name = name.substr(0, plusPos);
      fs::path p(name);
      if (p.is_absolute() && fs::exists(p)) {
        vm_->setCurrentScriptDir(fs::canonical(p).parent_path().string());
      } else if (!p.is_absolute()) {
        fs::path resolved = fs::current_path() / p;
        if (fs::exists(resolved)) {
          vm_->setCurrentScriptDir(fs::canonical(resolved).parent_path().string());
        }
      }
    }

    // Set app args if provided
    if (!appArgs.empty()) {
      auto arrRef = vm_->createHostArray();
      for (const auto &arg : appArgs) {
        auto strRef = vm_->createRuntimeString(arg);
        vm_->pushHostArrayValue(arrRef, compiler::Value::makeStringId(strRef.id));
      }
      vm_->setAppArgs(arrRef.id);
    }

    // Spawn the entry function as a goroutine (matching execute() behavior)
    vm_->spawnGoroutine(entryCallable, {});

    // If requested, process all goroutines until they're done
    if (processGoroutinesAfter) {
      processGoroutines();
    }
  }
  void tickGoroutines() {
    if (!initialized_)
      return;
    auto *sched = vm_->getScheduler();
    if (!sched)
      return;

    // Cheap idle probe. The dispatch loop's periodicYieldCheck fires this
    // callback every 8192 instructions; when a script runs with no sibling
    // goroutines, no deferred callbacks and no due sleepers, the full
    // main-fiber save below (operand-stack copy, globals map copy,
    // globals_stack_ vector-of-maps copy) plus the symmetric restore is
    // pure waste - measured at ~8% of a compile-heavy profile (_M_assign +
    // _M_move_assign). Skip it when a tick has nothing to do.
    //
    // "Nothing to do" MUST include the event-driven resume cases, or the
    // skipped tick eats exactly the work that was pending: a goroutine
    // parked on a fiber-suspending host call (EXTERNAL) resumes via an
    // ASYNC_HOST_COMPLETE event, drained by tickScheduler at the tick
    // START (event_queue_->processAll()). If the probe returns first,
    // that event sits in the queue and the parked goroutine never runs.
    // So: pending queue events, event-awaiting suspended goroutines, or
    // an abandoned-completion stash all force the tick.
    static const bool _idle_trace = std::getenv("HAVEL_TRACE_CYCLE") != nullptr;
    bool eq_pending = hostContext_ && hostContext_->eventQueue &&
                      hostContext_->eventQueue->size() > 0;
    if (!eq_pending) {
      sched->sweepAbandonedExternals();
    }
    if (!sched->hasPendingWork() && !eq_pending) {
      if (_idle_trace)
        ::havel::info("[INLINE_YIELD] idle: no pending scheduler work");
      return;
    }
    // Same conversion as execute(): a goroutine error must not escape the
    // engine as a non-std exception (std::terminate in the launcher).
    try {
      vm_->tickScheduler();
    } catch (const compiler::ScriptError &e) {
      convertUncaughtScriptError(e);
    } catch (const compiler::ScriptThrow &t) {
      convertUncaughtScriptError(t);
    }
  }

  // REPL runs disable the HotkeyWait keep-alive in processGoroutines so
  // execute() returns and the REPL loop takes over pumping (see
  // keepAliveForHotkeyWakes_).
  void setKeepAliveForHotkeyWakes(bool keepAlive) { keepAliveForHotkeyWakes_ = keepAlive; }

  compiler::VM *vm() const { return vm_.get(); }
  Modules *modules() const { return modules_.get(); }
  bool isInitialized() const { return initialized_; }

  // --- Auto-reload (spec: app.enableReload + `on reload { }`) ------------
  void setAutoReload(bool on) {
    if (on == auto_reload_enabled_.load())
      return;
    auto_reload_enabled_.store(on);
    if (on) {
      if (reload_watch_path_.empty()) {
        ::havel::error("[HavelEngine] auto-reload enabled but no script "
                       "path known yet; reload starts after execute()");
        return;
      }
      startReloadWatcher();
    } else {
      stopReloadWatcher();
    }
  }

  bool isAutoReload() const { return auto_reload_enabled_.load(); }

private:
  // ScriptError is a plain struct, not std::exception-derived, so an
  // uncaught script error escaping a goroutine ran past every launcher
  // boundary (ScriptStrategy catches std::exception) into std::terminate:
  // `go fn() { x = nil; y = x.foo }` aborted the process instead of
  // reporting. Report + convert like Pipeline::execute does, handing the
  // launcher the std::exception it already handles.
  [[noreturn]] void convertUncaughtScriptError(const compiler::ScriptError &e) {
    std::string msg = e.message;
    if (msg == "Uncaught exception" || msg.empty()) {
      // The dispatch conversion carries the real message in the value and
      // leaves `message` as a generic placeholder. String values resolve
      // through the VM so the text (not `<string:629>`) is reported.
      std::string v;
      if (vm_ && (e.value.isStringValId() || e.value.isStringId()))
        v = vm_->resolveStringKey(e.value);
      else
        v = e.value.toString();
      if (!v.empty() && v != "null")
        msg = v;
    }
    ::havel::errors::ErrorReporter::instance().errorAt(
        ::havel::errors::ErrorStage::VM, msg,
        static_cast<size_t>(std::max(1, static_cast<int>(e.line))),
        static_cast<size_t>(std::max(1, static_cast<int>(e.column))));
    ::havel::stdlib::notifyRuntimeError(msg);
    throw std::runtime_error(msg);
  }
  [[noreturn]] void convertUncaughtScriptError(const compiler::ScriptThrow &t) {
    std::string msg;
    if (vm_ && (t.value.isStringValId() || t.value.isStringId()))
      msg = vm_->resolveStringKey(t.value);
    else
      msg = t.value.toString();
    ::havel::errors::ErrorReporter::instance().error(
        ::havel::errors::ErrorStage::VM, msg);
    ::havel::stdlib::notifyRuntimeError(msg);
    throw std::runtime_error(msg);
  }

  // The mtime-poll watcher body, shared by setAutoReload and the
  // deferred start in execute(). Polls every 250ms; on change pushes
  // FILE_READY to the event queue.
  void startReloadWatcher() {
    if (reload_watcher_.joinable())
      return; // already running
    reload_watcher_stop_.store(false);
    reload_watcher_ = std::thread([this]() {
      namespace fs = std::filesystem;
      std::error_code ec;
      auto last = fs::last_write_time(reload_watch_path_, ec);
      if (ec)
        return;
      while (!reload_watcher_stop_.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        auto now = fs::last_write_time(reload_watch_path_, ec);
        if (ec)
          continue;
        if (now != last) {
          last = now;
          if (hostContext_ && hostContext_->eventQueue) {
            hostContext_->eventQueue->push(compiler::Event(compiler::EventType::FILE_READY));
          }
        }
      }
    });
  }

  void stopReloadWatcher() {
    reload_watcher_stop_.store(true);
    if (reload_watcher_.joinable()) {
      reload_watcher_.join();
    }
  }

public:
  // Re-compile the last-executed source and swap the main chunk. Globals
  // persist; the script's `on reload { }` body handles its own cleanup
  // (e.g. hotkeys). Runs outside any fiber context (from processGoroutines).
  void reloadScript() {
    if (!vm_ || reload_source_.empty())
      return;
    if (!modules_)
      return;
    try {
      compiler::PipelineOptions options = modules_->options();
      options.compile_unit_name = reload_compile_unit_;
      options.vm_override = vm_.get();
      for (const auto &[name, fn] : vm_->getHostFunctions()) {
        options.host_functions[name] = fn;
      }
      options.debugBytecode = config_.debugBytecode;
      options.debugEmitter = config_.debugEmitter;
      options.optimizeBytecode = config_.optimizeBytecode;
      auto chunk = compiler::compileToBytecodeChunk(reload_source_, "__main__", options);
      if (!chunk) {
        ::havel::error("[HavelEngine] reload: compilation failed");
        return;
      }
      auto shared_chunk = std::shared_ptr<compiler::BytecodeChunk>(std::move(chunk));
      vm_->storeMainChunk(shared_chunk);
      // Subscription lifetime (reload safety): drop every generic
      // event subscription from the OLD compile before the script's
      // `on reload { }` body runs - it re-subscribes against the new
      // chunk. Without this, repeated reloads stack handlers forever.
      if (hostContext_ && hostContext_->eventRuntime) {
        hostContext_->eventRuntime->clearAll();
      }
      // The script's own cleanup/re-register hook.
      if (auto *onReloadFn = vm_->getMainChunk()->getFunction("__on_reload__")) {
        uint32_t idx = vm_->getMainChunk()->getFunctionIndex(onReloadFn);
        vm_->callFunctionSync(compiler::Value::makeFunctionObjId(idx), {});
      }
    } catch (const std::exception &e) {
      ::havel::error("[HavelEngine] reload exception: {}", e.what());
    }
  }

  void shutdown() {
    if (!initialized_)
      return;
    // Stop the auto-reload watcher before tearing the VM down.
    if (auto_reload_enabled_.load()) {
      auto_reload_enabled_.store(false);
    }
    stopReloadWatcher();
    // Stop the native event sources before tearing the VM down.
    if (file_watcher_) {
      file_watcher_->stop();
    }
    if (window_event_source_) {
      window_event_source_->stop();
    }
    if (modules_) {
      modules_->shutdown();
    }
    // Delete the generic event bus (created with raw new in
    // Modules::initBridges; unique_ptr-style ownership lives here).
    if (hostContext_ && hostContext_->eventRuntime) {
      delete hostContext_->eventRuntime;
      const_cast<HostContext &>(*hostContext_).eventRuntime = nullptr;
    }
    if (vm_) {
      // Flush queued tier-2 compiles WHILE the JIT is still attached.
      // HAVEL_TIER2_FLUSH=1 asks for a shutdown drain, but ~VM() cannot do
      // it: setJITCompiler(nullptr) below releases backend_, and
      // drainPendingTier2Compiles returns at its !backend_ guard. Without
      // this the queue a whole run spent filling is dropped uncompiled and
      // tier2_compiled stays 0 on every run - the LLVM optimizing tier is
      // then never exercised by anything, gate or run.
      vm_->flushTier2Queue();
#ifdef HAVEL_ENABLE_LLVM
      // Drop the backend view before the VM deletes the JIT it owns.
      backend_.reset();
#endif
      vm_->setJITCompiler(nullptr);
    }
    vm_.reset();
    modules_.reset();
    hostContext_.reset();
    initialized_ = false;
  }

private:
  EngineConfig config_;
  std::shared_ptr<compiler::VM> vm_;
  std::shared_ptr<IO> io_holder_;
  std::shared_ptr<HotkeyManager> hotkeyManager_;
  std::shared_ptr<WindowManager> windowManager_;
  std::shared_ptr<BrightnessManager> brightnessManager_;
  std::shared_ptr<automation::AutomationManager> automationManager_;

#ifdef HAVEL_ENABLE_LLVM
  // Backend abstraction (TODO #18): the engine owns the ORC JIT through the
  // CompilerBackend boundary. The VM's tiering hooks keep talking to the
  // legacy JITCompiler interface (setJITCompiler), reached via legacy().
  std::unique_ptr<compiler::CompilerBackend> backend_;
#endif
  std::unique_ptr<HostContext> hostContext_;
  std::shared_ptr<Modules> modules_;
  std::unique_ptr<compiler::WatcherRegistry> watcher_registry_;
  bool initialized_ = false;
  std::unique_ptr<compiler::Fiber> main_script_fiber_;
  bool inline_yield_active_ = false;
  // When true (script-only runs), the processGoroutines loop keeps
  // pumping while hotkey goroutines sit in HotkeyWait so daemon-style
  // hotkey configs stay alive. REPL runs set this to false so
  // execute() returns and the REPL loop takes over pumping.
  bool keepAliveForHotkeyWakes_ = true;
  // Var names produced by emitVariableChanged from inside a goroutine's
  // dispatch loop. Drained by processGoroutines between scheduler ticks so
  // conditional hotkey re-evals happen outside any fiber context.
  std::vector<std::string> pending_var_changes_;
  std::mutex pending_var_changes_mutex_;

  // Auto-reload (spec: app.enableReload + `on reload { }`): a watcher
  // thread polls the script file's mtime; on change it pushes FILE_READY,
  // whose handler sets reload_pending_; processGoroutines runs the reload
  // outside any fiber context (re-compile, chunk swap, __on_reload__).
  std::atomic<bool> auto_reload_enabled_{false};
  std::atomic<bool> reload_watcher_stop_{false};
  std::atomic<bool> reload_pending_{false};
  // Native event sources (host/platform boundary) - publish into the
  // EventRuntime; the VM pump dispatches. Wired into the HostContext so
  // the EventBridge's subscriptions start them.
  std::unique_ptr<compiler::FileWatcher> file_watcher_;
  std::unique_ptr<compiler::WindowEventSource> window_event_source_;
  std::thread reload_watcher_;
  std::string reload_watch_path_;
  std::string reload_source_;
  std::string reload_compile_unit_;

  static compiler::Scheduler::SuspensionReason toSchedulerReasonPublic(uint8_t fiberReason) {
    using F = compiler::SuspensionReason;
    using S = compiler::Scheduler::SuspensionReason;
    switch (static_cast<F>(fiberReason)) {
    case F::NONE:
      return S::None;
    case F::YIELD:
      return S::None;
    case F::CHANNEL_RECV:
      return S::ChannelWait;
    case F::CHANNEL_SEND:
      return S::ChannelSendWait;
    case F::THREAD_JOIN:
      return S::ThreadWait;
    case F::TIMER:
      return S::TimerWait;
    case F::SLEEP:
      return S::SleepWait;
    case F::EXTERNAL:
      return S::None;
    case F::HOTKEY_WAIT:
      return S::HotkeyWait;
    case F::AWAIT:
      return S::None;
    case F::COROUTINE_WAIT:
      return S::CoroutineWait;
    default:
      return S::None;
    }
  }

  void processGoroutinesInline() {
    // Native UI teardown can clear the engine's VM before the final event
    // pump drains. That last pump has no work to schedule.
    if (!vm_)
      return;
    static const bool _trace = std::getenv("HAVEL_TRACE_CYCLE");
    if (_trace) {
      auto *_s = vm_->getScheduler();
    }
    if (inline_yield_active_) {
      if (_trace)
        ::havel::info("[INLINE_YIELD] early-return: inline_yield_active_");
      return;
    }
    auto *sched = vm_->getScheduler();
    if (!sched)
      return;

    // A wrapped module function's dispatch loop is on the C++ stack: the
    // ambient globals map is currently the MODULE's sidecar (the wrapper
    // swapped it). Running sibling goroutines now would make them resolve
    // their script-level globals (e.g. a nested-capture counter's `count`)
    // against the wrong scope - the sibling dies with a swallowed
    // "Undefined variable" ERROR and is marked Done. Defer sibling work to
    // the outer engine loop, which runs after the caller suspends and the
    // suspended module frame's state has been saved.
    if (vm_->moduleWrapperDepth() > 0) {
      if (_trace)
        ::havel::info("[INLINE_YIELD] early-return: moduleWrapperDepth={}",
                      vm_->moduleWrapperDepth());
      return;
    }

    // Check if current goroutine is the one being executed
    auto *current_g = sched->current();
    (void)current_g;

    // CRITICAL: in the runBytecodePipeline hotkey path the main script is
    // NOT scheduled as a goroutine; vm_->execute runs it directly. When
    // the script blocks inside a chunked sleep host function, our
    // yield_callback fires into this method, and startGoroutineCall
    // below then wipes the shared VM stack (`while(!stack.empty())
    // stack.pop_back()` in startGoroutineCall). Without saving the
    // half-consumed operand stack + frame arena into a fiber here
    // and restoring them afterwards, the next CALL opcode in __main__
    // reports "CALL Underflow! Stack size: 0 Expected: 2" (e.g. the
    // script's sleep(1000) call) and the throw escapes through
    // yield_callback, silently corrupting the main loop.
    // Save main's execution state into a private Fiber first, restore
    // it before returning so the sleep host fn's chunked loop resumes
    // with main's stack intact.
    if (!main_script_fiber_) {
      main_script_fiber_ = std::make_unique<compiler::Fiber>(0, 0, 0, "main-yield-snapshot");
    }
    vm_->saveFiberStatePublic(main_script_fiber_.get());

    // The caller (e.g. the current goroutine's time.sleep host fn) may have
    // an in-flight suspension_requested_ that belongs to IT, not to any
    // sibling goroutine we are about to run inline. executeOneStep() consumes
    // suspension_requested_ unconditionally (VM.cpp:~987) and calls suspend()
    // on whichever fiber it is given, so a sibling's first step here would
    // steal the caller's sleep request and both lose the sleep and misfire
    // the sibling. Preserve the caller's pending suspension, run siblings with
    // a clean VM suspension state, and restore it before reinstating main.
    const bool caller_susp = vm_->isSuspensionRequested();
    const uint8_t caller_susp_reason = vm_->getSuspensionReason();
    void *caller_susp_ctx = vm_->getSuspensionContext();
    const uint8_t caller_last_reason = vm_->getLastSuspensionReason();
    void *caller_last_ctx = vm_->getLastSuspensionContext();
    vm_->clearSuspensionRequest();
    vm_->clearLastSuspension();

    inline_yield_active_ = true;

    // Set when a goroutine's dispatch throws: the catch below must mark
    // it Done or it stays Runnable and the loop re-runs the failing
    // instruction forever (the old per-step executeOneStep mapped
    // VMExecutionResult::THREW to Done inside the switch).
    compiler::Scheduler::Goroutine *failing_g = nullptr;
    // A goroutine that exhausts its tick budget re-queues immediately and
    // pickNext() offers it again on the very next call. Without per-pass
    // tracking, ONE busy sibling (e.g. a hot while-loop goroutine) consumed
    // the entire 512-dispatch budget in a single pump invocation
    // (~512 x tick_duration), freezing the caller whose yield invoked the
    // pump: hotkey bodies ran but nothing else observed them for seconds.
    // Hold each goroutine to ONE tick per pass; re-queue the held ones
    // after the loop so the next pass continues fairly.
    std::unordered_set<uint32_t> ticked_this_pass;
    std::vector<compiler::Scheduler::Goroutine *> held;

    try {
      sched->drainDeferredCallbacks();
      sched->wakeSleepingGoroutines();
      // hoisted trace gates: this fires per yield callback (per 8192 instrs)
      static const bool _sleep_trace_inl = std::getenv("HAVEL_TRACE_SLEEP") != nullptr;
      if (_sleep_trace_inl) {
        // fprintf(stderr, "[SLEEPDBG] processGoroutinesInline enter susp_req=%d last_reason=%d
        // inline_active=%d\n", (int)vm_->isSuspensionRequested(),
        // (int)vm_->getLastSuspensionReason(), (int)inline_yield_active_);
      }

      const int budget = 512;
      int executed = 0;

      while (executed < budget) {
        auto *g = sched->pickNext();
        if (_trace) {
          ::havel::info("[INLINE_YIELD] pickNext returned g={} state={}", g ? g->id : 0,
                        g ? static_cast<int>(g->state.load()) : -1);
        }
        if (!g)
          break;
        if (!ticked_this_pass.insert(g->id).second) {
          // Already had its tick this pass: hold it out of the queues so
          // pickNext can offer a different goroutine (or none), then
          // re-queue below. Not counted against the budget.
          held.push_back(g);
          continue;
        }
        // Same exit invariant as processGoroutines: no user dispatch after
        // exit was requested mid-iteration (see the guard there).
        if (vm_->exit_requested_.load())
          break;

         failing_g = g;
        // Conditional `when` hotkey: re-check the condition on every trigger
        // and re-park when false, so its body never runs for this press.
        if (!vm_->hotkeyConditionAllows(g)) {
          held.push_back(g);
          continue;
        }

        if (g->state == compiler::Scheduler::GoroutineState::Created) {
          auto call_result = vm_->startGoroutineCall(g->callable, g->locals);
          if (_sleep_trace_inl) {
            fprintf(stderr, "[SLEEPDBG] startGoroutineCall g=%d result=%d\n", g->id,
                    (int)call_result);
          }
          if (call_result == compiler::VM::GoroutineCallResult::Failed ||
              call_result == compiler::VM::GoroutineCallResult::JITExecuted) {
            if (g->fiber)
              vm_->saveFiberStatePublic(g->fiber);
            g->state = compiler::Scheduler::GoroutineState::Done;
            executed++;
            continue;
          }
          g->state = compiler::Scheduler::GoroutineState::Runnable;
          if (g->fiber)
            vm_->saveFiberStatePublic(g->fiber);
        } else if (g->fiber) {
          vm_->loadFiberStatePublic(g->fiber);
        }

        g->state = compiler::Scheduler::GoroutineState::Running;
        if (g->fiber)
          g->fiber->state = compiler::FiberState::RUNNING;

        // Batched dispatch tick: instead of one executeOneStep() per
        // instruction (each paying try/catch, pending-call checks, debugger
        // branches and IP fixups; plus a full saveFiberState every 64
        // steps), run the computed-goto dispatch loop directly with an
        // approximate instruction budget. The loop returns on: frames
        // drained (Done), suspension request (sleep/channel/timer/await
        // - mapped below), tick budget expiry (yield to siblings), or a
        // complex opcode fallback (slow_dispatch_fallback path: re-enter
        // the old per-step loop for correctness).
        {
          // Keep the budget in units the dispatch counter understands
          // (8192-instruction checkpoints; a tick overshoots by < 8192).
          const uint64_t tick_budget = 65536;
          vm_->beginFastTick(tick_budget);
          // Stop depth 0: startGoroutineCall/loadFiberState left ONLY this
          // goroutine's frames on the VM stack (startGoroutineCall clears it;
          // the main snapshot was saved to main_script_fiber_ above), so
          // "drained" means every frame popped. Passing the entry depth here
          // (as an earlier revision did) made the loop run ZERO instructions
          // and frames_drained trivially true - every goroutine picked
          // inline was marked Done without executing anything
          // (window_goroutine_monitor.hv regression).
          const size_t entry_frames = 0;
          // parkIfPendingCallResult (fiber-suspending host calls) matches
          // the current goroutine via current_executing_fiber_, like the
          // engine processGoroutines loop does. Without it, runBlocking
          // gate passes (sched->current() is set by pickNext) but the park
          // mismatches: the Pending marker escapes, is neutralized to
          // null, and window.active() in a goroutine returns null
          // (window_goroutine_monitor.hv regression).
          vm_->current_executing_fiber_ = g->fiber;
          vm_->runDispatchLoopPublic(entry_frames);
          vm_->current_executing_fiber_ = nullptr;
          vm_->endFastTick();
          g->instructions_executed += static_cast<uint64_t>(vm_->fastTickConsumed());
          executed++;

          if (vm_->exit_requested_.load()) {
            if (g->fiber)
              vm_->saveFiberStatePublic(g->fiber);
            break;
          }

          const bool frames_drained = vm_->frameCountPublic() <= entry_frames;
          const auto last_reason = vm_->getLastSuspensionReason();

          if (frames_drained) {
            // Goroutine's entry function returned.
            if (g->fiber)
              vm_->saveFiberStatePublic(g->fiber);
            if (g->persistent) {
              // Persistent goroutines (hotkeys) re-park on HotkeyWait after
              // their body runs, mirroring the pump loop's outcome handling.
              // Marking them Done here makes wakeHotkey refuse every future
              // trigger ("ignoring trigger (awaiting cleanup)") and the
              // hotkey dies after firing once.
              g->state = compiler::Scheduler::GoroutineState::Suspended;
              g->suspension_reason = compiler::Scheduler::SuspensionReason::HotkeyWait;
              if (g->fiber) {
                g->fiber->state = compiler::FiberState::SUSPENDED;
                g->fiber->suspended_reason = compiler::SuspensionReason::HOTKEY_WAIT;
              }
            } else {
              g->state = compiler::Scheduler::GoroutineState::Done;
              if (g->fiber)
                g->fiber->state = compiler::FiberState::DONE;
            }
            // The reason (if any) belongs to this dispatch and has been
            // consumed; clear it so the next sibling's dispatch does not see
            // it as a stale entry.
            vm_->clearLastSuspension();
          } else if (last_reason != 0) {
            // Suspension: the dispatch loop stashed the reason/context on
            // last_suspension_* at its periodic checkpoint. Resolve the
            // wait handle from the fiber the VM suspended.
            if (g->fiber)
              vm_->saveFiberStatePublic(g->fiber);
            auto fiber_reason = g->fiber->suspended_reason;
            void *context = g->fiber->suspension_context;
            if (fiber_reason == compiler::SuspensionReason::NONE) {
              // The fiber itself never suspended: last_reason is a STALE
              // VM-level reason left by a PREVIOUS sibling's dispatch (the
              // clear above runs once per invocation, but each sibling
              // dispatch re-stashes its own reason). Suspending here would
              // park the goroutine with reason None and no wake path -
              // permanently bricked (the hotkey-under-load stall: the hotkey
              // goroutine picked after a busy sibling's sleep consumed zero
              // instructions and was never seen again). Clear the stale
              // reason and leave the goroutine Running so the yield below
              // re-queues it and the next pick re-runs it cleanly.
              vm_->clearLastSuspension();
              if (std::getenv("HAVEL_TRACE_SLEEP")) {
                fprintf(stderr, "[SLEEPDBG] inline stale-reason gid=%d last_reason=%d -> requeue\n",
                        g->id, (int)last_reason);
              }
            } else {
              if (std::getenv("HAVEL_TRACE_SLEEP")) {
                fprintf(stderr, "[SLEEPDBG] inline suspend gid=%d fiber_reason=%d last_reason=%d\n",
                        g->id, (int)fiber_reason, (int)last_reason);
              }
              sched->suspend(g, toSchedulerReasonPublic(static_cast<uint8_t>(fiber_reason)));
              if (fiber_reason == compiler::SuspensionReason::SLEEP) {
                int64_t ms = reinterpret_cast<intptr_t>(context);
                g->wait_handle.type = compiler::Scheduler::AwaitableType::SLEEP;
                g->wait_handle.deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
              }
              if (fiber_reason == compiler::SuspensionReason::COROUTINE_WAIT) {
                uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
                g->wait_handle.type = compiler::Scheduler::AwaitableType::COROUTINE;
                g->wait_handle.target_id = co_id;
              }
              if (fiber_reason == compiler::SuspensionReason::THREAD_JOIN) {
                uint32_t tid = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
                g->wait_handle.type = compiler::Scheduler::AwaitableType::THREAD_JOIN;
                g->wait_handle.target_id = tid;
              }
              if (fiber_reason == compiler::SuspensionReason::CHANNEL_RECV) {
                uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
                g->wait_handle.type = compiler::Scheduler::AwaitableType::CHANNEL_RECV;
                g->wait_handle.target_id = ch_id;
              }
              if (fiber_reason == compiler::SuspensionReason::TIMER) {
                uint32_t timer_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(context));
                g->wait_handle.type = compiler::Scheduler::AwaitableType::TIMER_WAIT;
                g->wait_handle.target_id = timer_id;
              }
              // The reason has been consumed into sched->suspend + the wait
              // handle. Clear it (mirrors the pump loop's clearLastSuspension
              // after its own outcome handling) so the next sibling's
              // dispatch is not poisoned by this goroutine's reason.
              vm_->clearLastSuspension();
            }
          } else {
            // Tick budget expired (or complex-opcode fallback): remain
            // Runnable and let the scheduler re-queue.
            if (g->fiber)
              vm_->saveFiberStatePublic(g->fiber);
            if (std::getenv("HAVEL_TRACE_SLEEP")) {
              fprintf(stderr, "[SLEEPDBG] inline tick-done gid=%d frames=%zu entry=%zu\n", g->id,
                      vm_->frameCountPublic(), entry_frames);
            }
          }
        }

        if (g->state == compiler::Scheduler::GoroutineState::Running) {
          if (g->fiber)
            vm_->saveFiberStatePublic(g->fiber);
          sched->yield(g);
        }

        if (vm_->exit_requested_.load())
          break;
      }
    } catch (const std::exception &ex) {
      // A goroutine's dispatch threw (uncaught script error): mark it
      // Done like the old per-step ERROR mapping so the scheduler does
      // not re-run the failing instruction forever. Also disarm the tick
      // budget: an in-flight budget would make unrelated callFunctionSync
      // executions (host fns, module loads) return early mid-function.
      vm_->endFastTick();
      if (failing_g) {
        ::havel::error("goroutine {} failed: {}", failing_g->id, ex.what());
        failing_g->state = compiler::Scheduler::GoroutineState::Done;
        if (failing_g->fiber) {
          failing_g->fiber->had_error = true;
          failing_g->fiber->error_message = ex.what();
          failing_g->fiber->state = compiler::FiberState::DONE;
        }
      }
    } catch (...) {
      vm_->endFastTick();
      if (failing_g) {
        failing_g->state = compiler::Scheduler::GoroutineState::Done;
        if (failing_g->fiber)
          failing_g->fiber->state = compiler::FiberState::DONE;
      }
      // Reset inline_yield_active_ so scheduling isn't frozen.
    }

    // Re-queue goroutines held out after their one tick this pass (see the
    // held vector above). Only still-runnable ones go back; suspended
    // (their tick ended in a wait) and Done goroutines are already parked
    // by their outcome handling. Runs after the catch too, so an exception
    // in one sibling's dispatch cannot strand the held ones.
    for (auto *h : held) {
      // Runnable and Running are re-queued. Created must be too: a persistent
      // hotkey sits in Created from requeueFront() until its body finishes,
      // so a second pick inside the same pass puts it here while still
      // Created - and dropping it left the goroutine in no queue at all, so
      // pickNext() never offered it again and the hotkey died permanently
      // (test_hk_starvation_repeated: 1 of 10 triggers fired). Suspended and
      // Done are excluded: their outcome handling already parked them.
      //
      // NO saveFiberState here. A held goroutine was never dispatched in
      // this pass, so its fiber already holds its own correct last-saved
      // state. Saving now would snapshot whatever frames the LAST dispatch
      // left on the VM - frequently main's, because main is itself a
      // scheduler goroutine whose 5ms sleep deadline expires constantly,
      // and the suspension branch does not wipe the VM after saving. That
      // overwrote the goroutine's fiber with __main__'s bytecode position:
      // on resume it executed main's deadline loop instead of its own body,
      // parked for 5ms, got woken, and looped forever (40 zombies,
      // "every goroutine must finish, got 0" - and the all-or-nothing
      // goroutines:0 variant where every goroutine_done store was lost).
      // test_timer_stress_many_timers failed 1-in-3 even at load 0.4 on
      // havel-3 (b4a8a5e9) and deterministically under load on main; this
      // comment is the union of havel-3's aa8bbbea8 and main's 1130ff567,
      // which fixed the same defect independently.
      if (h && h->state != compiler::Scheduler::GoroutineState::Suspended &&
          h->state != compiler::Scheduler::GoroutineState::Done) {
        if (h->state == compiler::Scheduler::GoroutineState::Created) {
          sched->requeuePreservingState(h);
        } else {
          sched->yield(h);
        }
      }
    }
    held.clear();

    // Restore the main-script snapshot we saved above so the shared VM
    // stack and frame arena match __main__'s half-run state - see
    // explanation at saveFiberStatePublic above.
    if (main_script_fiber_) {
      // Reinstate the caller's own pending suspension (saved above) now that
      // sibling goroutines are done, so the caller's dispatch resumes and
      // properly suspends the CURRENT goroutine instead of a sibling.
      if (caller_susp) {
        vm_->requestSuspension(caller_susp_reason, caller_susp_ctx);
      }
      vm_->setLastSuspension(caller_last_reason, caller_last_ctx);
      vm_->loadFiberStatePublic(main_script_fiber_.get());
      if (std::getenv("HAVEL_TRACE_SLEEP")) {
        // fprintf(stderr, "[SLEEPDBG] processGoroutinesInline exit last_reason=%d susp_req=%d\n",
        // (int)vm_->getLastSuspensionReason(), (int)vm_->isSuspensionRequested());
      }
    }

    inline_yield_active_ = false;
  }

  void processGoroutines() {
    auto *sched = vm_->getScheduler();
    if (!sched)
      return;

    // Ensure current_chunk is set for plain functions (not closures)
    auto mainChunk = vm_->getMainChunk();
    if (mainChunk) {
      vm_->setCurrentChunkPublic(mainChunk.get());
    }

    // Per-tick dispatch with a bounded instruction budget. The pump must
    // never run a goroutine unbounded: a body that loops without sleeping
    // or awaiting (e.g. a busy async-task spawned at startup) would never
    // return from runDispatchLoopPublic and would wedge the entire
    // single-threaded pump - hotkeys, timers and input stop being
    // serviced (the launch freeze seen at
    // "pickNext Created gid=.. async-task" + startGoroutineCall).
    // Same discipline as processGoroutinesInline: the budget is
    // approximate (8192-instruction checkpoints, < 8192 overshoot).
    auto dispatchTick = [this](compiler::Scheduler::Goroutine *g) {
      const uint64_t tick_budget = 65536;
      vm_->beginFastTick(tick_budget);
      vm_->current_executing_fiber_ = g->fiber;
      // Same reentrancy guard as processGoroutinesInline: the VM's
      // periodicYieldCheck invokes yield_callback_ (which IS
      // processGoroutinesInline) every 8192 instructions. Without the
      // guard, a long-running goroutine's tick would re-enter the full
      // inline pump mid-dispatch and recursively re-run the same
      // goroutine (plus re-copy the main-script fiber state) forever.
      const bool prev_inline = inline_yield_active_;
      inline_yield_active_ = true;
      try {
        vm_->runDispatchLoopPublic(0);
      } catch (...) {
        inline_yield_active_ = prev_inline;
        // Unarm the budget on error: an in-flight budget makes unrelated
        // callFunctionSync executions (host fns, module loads) return
        // early mid-function.
        vm_->endFastTick();
        vm_->current_executing_fiber_ = nullptr;
        throw;
      }
      inline_yield_active_ = prev_inline;
      vm_->current_executing_fiber_ = nullptr;
      vm_->endFastTick();
      g->instructions_executed += static_cast<uint64_t>(vm_->fastTickConsumed());
    };

    for (;;) {
      if (vm_->exit_requested_.load())
        break;

      if (hostContext_->eventQueue) {
        hostContext_->eventQueue->processAll();
      }
      // Async-host-call completions whose waiter was missing at delivery
      // time are stashed by the scheduler; hand them to any goroutine
      // that has since parked on the same token (see tickScheduler for
      // the parallel sweep on the tick-driven paths).
      if (auto *sched = vm_->getScheduler()) {
        sched->sweepAbandonedExternals();
      }
      // Generic event bus: run queued events' matching subscriptions'
      // handlers in VM context (never on backend threads - producers
      // publish; the runtime dispatches; handlers execute here).
      if (hostContext_->eventRuntime) {
        hostContext_->eventRuntime->dispatch();
      }
      // Auto-reload: FILE_READY events set reload_pending_; run the
      // reload OUTSIDE any fiber context (a nested callFunctionSync
      // inside a goroutine frame wedges the pipeline, same as the
      // conditional-hotkey re-eval arm).
      if (reload_pending_.exchange(false)) {
        reloadScript();
      }
      sched->drainDeferredCallbacks(compiler::FiberPriority::NORMAL);

      sched->wakeSleepingGoroutines();
      auto *g = sched->pickNext();
      if (!g) {
        size_t sc = sched->suspendedCount();
        if (sc == 0)
          break;
        // Persistent hotkeys park in Suspended+HotkeyWait and are woken
        // asynchronously by the input listener thread (wakeHotkey). They are
        // not a deadlock: keep pumping so the wake is picked up. Without this
        // the self-hosted path exits as soon as a hotkey-only script parks,
        // so its hotkeys can never fire (native mode covers this with the UI
        // backend's runEventLoop).
        //
        // Rate-limited STALL diagnostics: pickNext-null is a *normal* transient
        // whenever two goroutines are asleep at once. Only surface it when it
        // persists across a wall-clock second and the idle sleeper's deadline
        // has actually passed (deadlineDueMs > 0), i.e. a lost wakeup, versus
        // a still-future deadline (healthy bounded wait, < 0).
        if (std::getenv("HAVEL_TRACE_SCHED_STALL")) {
          static time_t s_last_stall_log = 0;
          time_t now_sec = ::time(nullptr);
          // Gate on a genuine lost-wakeup shape (hasStallIndicator), not
          // on pickNext-null alone: a fully-idle hotkey daemon parks every
          // persistent goroutine in Suspended+HotkeyWait by design, and
          // dumping that 200+ times a second trained everyone to ignore
          // the signal the diagnostic exists to catch.
          if (now_sec != s_last_stall_log && sched->hasStallIndicator()) {
            s_last_stall_log = now_sec;
            sched->dumpGoroutineStates("HavelEngine-pickNext-null stall");
          }
        }
        if (sched->hasHotkeyWaitSuspended()) {
          // Script-only runs (daemon-style hotkey configs) keep pumping so
          // asynchronously-pressed hotkeys still fire; the app is meant to
          // stay alive after the main script parks. REPL runs must NOT:
          // engine.execute() has to return so the REPL loop can take over
          // pumping (runMinimalReplLoop). With the keep-alive on, -m --repl
          // wedged here forever right after the script's prints - REPL
          // banner never appeared.
          if (keepAliveForHotkeyWakes_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
          }
          // REPL mode: hotkey-wait goroutines never carry sleep deadlines,
          // so the deadline check below breaks the loop for us.
        }
        // Check if any sleeping goroutine has a deadline that will wake it
        auto deadline = sched->nextSleepDeadline();
        if (!deadline)
          break; // No sleeping goroutines with deadlines - would hang forever
        auto now = std::chrono::steady_clock::now();
        if (*deadline <= now)
          continue; // Already expired, retry immediately
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(*deadline - now).count();
        auto sleepMs = std::min(ms, 100L); // Cap at 100ms to stay responsive to exit_requested
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        continue;
      }

      // Exit invariant: once exit was requested (exit()/sys.exit from any
      // goroutine), no further user bytecode may dispatch. The loop-top
      // check is not enough: a goroutine's own dispatch or a timer/
      // deferred callback inside this iteration can request exit, and the
      // pre-dispatch work above (timer wakeups, event dispatch) then handed
      // the pump a goroutine whose captured upvalue cells are being closed
      // by the exiting main script - resuming it computed on torn state
      // and threw Type mismatch (test_hk_starvation_repeated flake,
      // traced: dispatching gid=4 exit_req=1).
      if (vm_->exit_requested_.load())
        break;

      // Set as current goroutine so VM opcodes can access it via scheduler_->current()
      sched->setCurrent(g);
      if (!vm_->hotkeyConditionAllows(g)) {
        continue;
      }
      // Start and run this goroutine to completion
      // pickNext() returns goroutines with Runnable or Created state (does NOT change state).
      if (g->state == compiler::Scheduler::GoroutineState::Created) {
        const bool traceStart = std::getenv("HAVEL_TRACE_HOTKEY_START") != nullptr;
        if (traceStart) {
          ::havel::debug("[HavelEngine] pickNext: gid={} name='{}' state=Created dispatch=start",
                         g->id, g->name);
        }
        auto result = vm_->startGoroutineCall(g->callable, g->locals);
        if (traceStart) {
          ::havel::debug("[HavelEngine] startGoroutineCall: gid={} dispatch={}", g->id, result);
        }
        if (result != compiler::VM::GoroutineCallResult::Failed) {
          g->state = compiler::Scheduler::GoroutineState::Runnable;
        dispatchTick(g);
        } else {
          g->state = compiler::Scheduler::GoroutineState::Done;
          if (g->update_callback_id != 0) {
            vm_->releaseCallback(g->update_callback_id);
            g->update_callback_id = 0;
          }
        }
      } else if (g->state == compiler::Scheduler::GoroutineState::Runnable ||
                 g->state == compiler::Scheduler::GoroutineState::Running) {
        // Update goroutines restart via startGoroutineCall (fresh each tick)
        if (g->update_interval_ms > 0) {
          auto result = vm_->startGoroutineCall(g->callable, g->locals);
          if (result != compiler::VM::GoroutineCallResult::Failed) {
            g->state = compiler::Scheduler::GoroutineState::Runnable;
            dispatchTick(g);
          } else {
            g->state = compiler::Scheduler::GoroutineState::Done;
            if (g->update_callback_id != 0) {
              vm_->releaseCallback(g->update_callback_id);
              g->update_callback_id = 0;
            }
          }
        } else {
          // Resumed goroutine (unparked from await/sleep)
          if (g->fiber) {
            vm_->loadFiberStatePublic(g->fiber);
            // Replace placeholder null with actual resume_value.
            // deliverResumeValue wraps channel-iterator resumes (Pending
            // marker) into the {first,second,done} object the loop expects.
            if (g->wait_handle.awaiting_event()) {
              vm_->deliverResumeValue(g->wait_handle.type, g->wait_handle.resume_value,
                                      g->wait_handle.target_id, g->channel_iter_pending);
              g->wait_handle.clear();
              g->channel_iter_pending = false;
            }
          }
          if (std::getenv("HAVEL_TRACE_RESUME")) {
            uint32_t tip = UINT32_MAX;
            size_t nframe = 0;
            if (g->fiber && !g->fiber->call_stack.empty()) {
              tip = g->fiber->call_stack.back().ip;
              nframe = g->fiber->call_stack.size();
            }
            ::havel::info("[RESUMEDBG] gid={} name='{}' topFrameIp={} nframes={} fiberIp={} "
                          "waitType={} updInt={}",
                          g->id, g->name, tip, nframe, g->fiber ? g->fiber->ip : UINT32_MAX,
                          (int)g->wait_handle.type, g->update_interval_ms);
          }
          dispatchTick(g);
        }
      }

      // Check if the goroutine suspended (await/sleep) or finished
      uint8_t lastReason = vm_->getLastSuspensionReason();
      if (std::getenv("HAVEL_TRACE_SLEEP")) {
        long dueMs = 0;
        uint32_t fip = UINT32_MAX;
        unsigned fstate = 0;
        if (g->fiber) {
          fip = g->fiber->ip;
          fstate = (unsigned)g->fiber->state;
        }
        {
          std::lock_guard wlock(g->wait_handle_mutex_);
          auto dl = g->wait_handle.deadline;
          if (dl != std::chrono::steady_clock::time_point{}) {
            dueMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - dl)
                        .count();
          }
        }
        std::cerr << "[SLEEPDBG] after-run gid=" << g->id << " lastReason=" << (int)lastReason
                  << " gstate=" << (int)g->state.load() << " fiberIp=" << fip
                  << " fiberState=" << fstate << " waitDueMs=" << dueMs
                  << " updInt=" << g->update_interval_ms << "\n";
      }
      void *lastContext = vm_->getLastSuspensionContext();
      // true when the goroutine's frames fully drained (its entry returned).
      // false with lastReason==0 means the dispatch stopped early: tick
      // budget expired (fast path) or a complex-opcode slow fallback.
      const bool frames_drained = vm_->frameCountPublic() <= 0;
      if (lastReason != 0) {
        // Goroutine suspended - save fiber state and mark as Suspended
        vm_->clearLastSuspension();
        if (g->fiber) {
          vm_->saveFiberStatePublic(g->fiber);
        }
        auto schedReason = toSchedulerReasonPublic(lastReason);
        g->state = compiler::Scheduler::GoroutineState::Suspended;
        g->suspension_reason = schedReason;
        if (g->fiber) {
          g->fiber->state = compiler::FiberState::SUSPENDED;
          g->fiber->suspended_reason = static_cast<compiler::SuspensionReason>(lastReason);
        }
        // For SLEEP, set the deadline on the wait_handle
        if (static_cast<compiler::SuspensionReason>(lastReason) ==
            compiler::SuspensionReason::SLEEP) {
          auto ms = reinterpret_cast<intptr_t>(lastContext);
          if (std::getenv("HAVEL_TRACE_SLEEP")) {
            std::cerr << "[SLEEPDBG] park gid=" << g->id << " ms=" << ms
                      << " lastReason=" << (int)lastReason << "\n";
          }
          {
            std::lock_guard wlock(g->wait_handle_mutex_);
            g->wait_handle.type = compiler::Scheduler::AwaitableType::SLEEP;
            g->wait_handle.deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
          }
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
          std::lock_guard wlock(g->wait_handle_mutex_);
          switch (static_cast<compiler::SuspensionReason>(lastReason)) {
          case compiler::SuspensionReason::THREAD_JOIN: {
            uint32_t tid = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            g->wait_handle.type = compiler::Scheduler::AwaitableType::THREAD_JOIN;
            g->wait_handle.target_id = tid;
            break;
          }
          case compiler::SuspensionReason::CHANNEL_RECV: {
            uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            g->wait_handle.type = compiler::Scheduler::AwaitableType::CHANNEL_RECV;
            g->wait_handle.target_id = ch_id;
            break;
          }
          case compiler::SuspensionReason::CHANNEL_SEND: {
            uint32_t ch_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            g->wait_handle.type = compiler::Scheduler::AwaitableType::CHANNEL_SEND;
            g->wait_handle.target_id = ch_id;
            break;
          }
          case compiler::SuspensionReason::COROUTINE_WAIT: {
            uint32_t co_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            g->wait_handle.type = compiler::Scheduler::AwaitableType::COROUTINE;
            g->wait_handle.target_id = co_id;
            break;
          }
          case compiler::SuspensionReason::TIMER: {
            uint32_t timer_id = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lastContext));
            g->wait_handle.type = compiler::Scheduler::AwaitableType::TIMER_WAIT;
            g->wait_handle.target_id = timer_id;
            break;
          }
          default:
            break;
          }
        }
        if (sched->current() == g) {
          sched->clearCurrent();
        }
      } else if (g->update_interval_ms > 0) {
        // Update goroutines: reset and re-suspend with SleepWait
        sched->clearCurrent();
        g->ip = 0;
        g->stack.clear();
        g->locals.clear();
        auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(g->update_interval_ms);
        {
          std::lock_guard wlock(g->wait_handle_mutex_);
          g->wait_handle.type = compiler::Scheduler::AwaitableType::SLEEP;
          g->wait_handle.deadline = deadline;
        }
        g->state = compiler::Scheduler::GoroutineState::Suspended;
        g->suspension_reason.store(compiler::Scheduler::SuspensionReason::SleepWait,
                                   std::memory_order_release);
      } else if (g->persistent) {
        // Persistent goroutines (hotkey system): re-suspend instead of Done.
        g->state = compiler::Scheduler::GoroutineState::Suspended;
        g->suspension_reason = compiler::Scheduler::SuspensionReason::HotkeyWait;
        if (g->fiber) {
          g->fiber->state = compiler::FiberState::SUSPENDED;
          g->fiber->suspended_reason = compiler::SuspensionReason::HOTKEY_WAIT;
        }
        if (sched->current() == g) {
          sched->clearCurrent();
        }
      } else if (frames_drained) {
        g->state = compiler::Scheduler::GoroutineState::Done;
        if (g->fiber) {
          g->fiber->state = compiler::FiberState::DONE;
        }
        if (g->update_callback_id != 0) {
          vm_->releaseCallback(g->update_callback_id);
          g->update_callback_id = 0;
        }
        // Publish the result and wake anyone parked on a join of this
        // goroutine. Without this the joiner stayed suspended forever:
        // nothing in the completion path ever unparked a THREAD_JOIN waiter.
        //
        // The goroutine's return value is the top of the VM operand stack:
        // doReturn() pops it there and nothing else consumes it before this
        // point.
        {
          compiler::Value result = vm_->stack.empty() ? compiler::Value::makeNull()
                                                       : vm_->stack.back();
          sched->publishCompletion(g, result);
        }
      } else {
        // Tick budget expired (or complex-opcode slow fallback): the
        // goroutine is still mid-run. Preserve its fiber state and put it
        // back on the run queue so the pump keeps servicing siblings
        // (hotkeys, timers, other async tasks) instead of spinning on this
        // goroutine forever.
        if (g->fiber)
          vm_->saveFiberStatePublic(g->fiber);
        sched->yield(g);
      }

      // Drain any var_names queued from inside the goroutine's dispatch
      // loop. By this point current_executing_fiber_ is null (set to nullptr
      // after runDispatchLoopPublic / yield), so conditional-hotkey re-eval
      // callbacks execute with no active fiber and cannot wedge the dispatch
      // frame that produced the VAR_CHANGED event. This runs for every
      // goroutine tick, including the last one before exit_requested_
      // terminates the loop, fixing the stale-hotkey-cache bug when a
      // goroutine calls exit(1) after mutating a condition dependency.
      drainPendingVarChanges();
    }

    // Clean up any remaining update goroutine GC roots
    {
      auto ids = sched->collectUpdateCallbackIds();
      for (auto cbid : ids) {
        vm_->releaseCallback(cbid);
      }
    }
  }
};

} // namespace havel
