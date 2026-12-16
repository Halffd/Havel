#include "core/init/Havel.hpp"
#include "core/io/KeyMapModule.hpp"
#include <cstdio>
#include <sstream>
#include "havel-lang/runtime/Modules.hpp"
#include "havel-lang/runtime/events/EventRuntime.hpp"
#include "havel-lang/runtime/concurrency/Scheduler.hpp"
#include "havel-lang/runtime/concurrency/Fiber.hpp"
#include "havel-lang/runtime/concurrency/DependencyTracker.hpp"
#include "havel-lang/runtime/execution/ExecutionEngine.hpp"
#include "havel-lang/compiler/module/HavelAPI.hpp"
#include "core/hotkey/HotkeyActionWrapper.hpp"
// AutomationSuite removed (deprecated)
#include "core/config/ConfigManager.hpp"
#include "core/io/IO.hpp"
#include "utils/ExitHandler.hpp"
#include "core/hotkey/HotkeyManager.hpp"
#include "core/window/WindowManager.hpp"
#include "core/BrightnessManager.hpp"
#include "core/automation/AutomationManager.hpp"
#include "modules/HostModules.hpp"
#include "utils/StartupTiming.hpp"
#ifdef HAVEL_ENABLE_LLVM
#include "havel-lang/compiler/BytecodeOrcJIT.h"
#endif
#include "core/display/DisplayManager.hpp"
#include "core/media/AudioManager.hpp"
#include "core/io/EventListener.hpp"
#include "core/io/KeyTap.hpp"
#include "utils/Logger.hpp"
#include "utils/DebugFlags.hpp"
#include "core/util/Env.hpp"
#include "utils/InstallPaths.hpp"
#include "core/net/NetworkManager.hpp"
#include "host/ServiceRegistry.hpp"
#include "host/image/ImageService.hpp"
#include "havel-lang/stdlib/HotkeyModule.hpp"
#include <csignal>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>

namespace havel {

// Static instance pointer
Havel *Havel::instance = nullptr;

// Constants for timing
constexpr int PERIODIC_INTERVAL_MS = 100;
constexpr int WINDOW_CHECK_INTERVAL_MS = 100;
constexpr int CONFIG_CHECK_INTERVAL_S = 5;

Havel::Havel(bool isStartup, std::string scriptFile, bool repl, bool gui,
             const std::vector<std::string> &args, bool headless)
    : lastCheck(std::chrono::steady_clock::now()),
      lastWindowCheck(std::chrono::steady_clock::now()), guiMode(gui), replMode(repl),
      headlessMode(headless), scriptFile(scriptFile), commandLineArgs(args) {
  if (instance) {
    throw std::runtime_error("Havel instance already exists");
  }
  instance = this;

  try {
    setupSignalHandling();
    initialize(isStartup);
    startPeriodicTimer();
    initialized = true;
  } catch (const std::exception &e) {
    error("Failed to initialize Havel: " + std::string(e.what()));
    cleanup();
    throw;
  }
}

Havel::~Havel() {
  cleanup();
  if (instance == this) {
    instance = nullptr;
  }
  if (debugging::debug_io)
    debug("Havel destroyed");
}

void Havel::initialize(bool isStartup) {
  if (debugging::debug_io)
    debug("Initializing HvC components...");
  if (debugging::debug_io)
    debug("isStartup: " + std::to_string(isStartup));
  if (debugging::debug_io)
    debug("GUI: " + std::to_string(guiMode));

  auto t0 = havel::startup_now();

  // Initialize in dependency order
  io = std::make_shared<IO>();
  if (headlessMode) {
    io->SetHeadlessMode(true);
    DisplayManager::SetHeadlessMode(true);
    ::setenv("HAVEL_HEADLESS", "1", 1);
  }
  if (replMode) {
    io->SetEventListenerThreaded(false);
  }
  auto t = havel::startup_now();
  havel::startup_timing_report("IO-create", t0);
  if (!io) {
    throw std::runtime_error("Failed to create IO manager");
  }

  // Create HotkeyManager (depends on IO)
  hotkeyManager = std::make_shared<HotkeyManager>(io);
  havel::startup_timing_report("HotkeyManager-create", t);
  t = havel::startup_now();
  if (!hotkeyManager) {
    throw std::runtime_error("Failed to create HotkeyManager");
  }

  if (!headlessMode) {
    windowManager = std::make_shared<WindowManager>();
    havel::startup_timing_report("WindowManager-create", t);
    t = havel::startup_now();
  }
  audioManager = std::make_shared<AudioManager>(AudioBackend::AUTO);
  havel::startup_timing_report("AudioManager-init", t);
  t = havel::startup_now();

  automationManager = std::make_shared<automation::AutomationManager>(io);
  havel::startup_timing_report("AutomationManager-create", t);
  t = havel::startup_now();

  if (!headlessMode) {
    brightnessManager = std::make_shared<BrightnessManager>();
    havel::startup_timing_report("BrightnessManager-create", t);
    t = havel::startup_now();
  }

  // Initialize NetworkManager (singleton)
  networkManager = std::shared_ptr<net::NetworkManager>(&net::NetworkManager::getInstance(),
                                                        [](net::NetworkManager *) {});
  havel::startup_timing_report("NetworkManager-init", t);
  t = havel::startup_now();

#ifdef ENABLE_HAVEL_LANG
  if (debugging::debug_io)
    debug("Initializing bytecode VM and HostBridge...");

  // Create host context
  hostContext = std::make_unique<HostContext>();
  hostContext->io = io.get();
  hostContext->windowManager = windowManager.get();
  hostContext->hotkeyManager = hotkeyManager.get();
  hostContext->audioManager = audioManager.get();
  hostContext->networkManager = networkManager.get();
  hostContext->automationManager = automationManager.get();
  hostContext->brightnessManager = brightnessManager.get();

  // Create VM
  bytecodeVM = std::make_unique<compiler::VM>(*hostContext);
  hostContext->vm = bytecodeVM.get();
  havel::startup_timing_report("VM-create", t);
  t = havel::startup_now();

#ifdef HAVEL_ENABLE_LLVM
  // Initialize JIT if enabled
  bool useJIT = Configs::Get().Get<bool>("Compiler.JIT", true) ||
                (std::getenv("HAVEL_TIERING") && std::string(std::getenv("HAVEL_TIERING")) != "0");
  // Override with CLI config if present (assuming this->commandLineArgs or similar)
  // For now we check the instance-level config if we had it, but Havre uses LaunchConfig in
  // Launcher. We'll trust the ConfigManager which should be updated by Launcher.

  if (useJIT) {
    if (debugging::debug_io)
      debug("JIT compilation enabled");
    auto jit = std::make_unique<compiler::BytecodeOrcJIT>();
    jit->setCompilationVM(bytecodeVM.get());

    // Check for debug JIT
    if (Configs::Get().Get<bool>("Compiler.DebugJIT", false)) {
      jit->setDebugMode(true);
    }

    // Check for assembly dumping
    if (Configs::Get().Get<bool>("Compiler.OutputAsm", false)) {
      jit->setDumpAsmToFile(true);
    }

    // Check for IR dumping
    if (Configs::Get().Get<bool>("Compiler.DumpIR", false)) {
      jit->setDumpIR(true);
    }

    jit->setShowWarnings(Configs::Get().Get<bool>("Compiler.JITWarnings", true));
    std::string jitTargetOS = Configs::Get().Get<std::string>("Compiler.JITTargetOS", "");
    std::transform(jitTargetOS.begin(), jitTargetOS.end(), jitTargetOS.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (jitTargetOS == "linux") {
      jit->setTargetOS(compiler::BytecodeOrcJIT::TargetOS::Linux);
    } else if (jitTargetOS == "windows" || jitTargetOS == "win") {
      jit->setTargetOS(compiler::BytecodeOrcJIT::TargetOS::Windows);
    } else if (jitTargetOS == "macos" || jitTargetOS == "darwin" || jitTargetOS == "mac") {
      jit->setTargetOS(compiler::BytecodeOrcJIT::TargetOS::MacOS);
    } else if (jitTargetOS == "wasm") {
      jit->setTargetOS(compiler::BytecodeOrcJIT::TargetOS::Wasm);
    } else {
      jit->setTargetOS(compiler::BytecodeOrcJIT::TargetOS::Native);
    }

    // Hook up to VM
    bytecodeVM->setHotFunctionCallback([](const compiler::BytecodeFunction &func) {
      // JIT compilation will be handled by the VM's tiering system
    });
    bytecodeVM->setHotTraceCallback([jitPtr = jit.get()](const compiler::BytecodeFunction &func,
                                                         uint32_t start_ip, uint64_t hot_count) {
      if (jitPtr) {
        jitPtr->compileTrace(func, start_ip, hot_count);
      }
    });
    bytecodeVM->setJITCompiler(std::move(jit));
  }
#endif

  // Set search paths BEFORE modules_->install() so eager plugin
  // registration (registerBitModule → vm.loadModule("bit/bit"))
  // can resolve sidecar .hv files. Bytecode caches live only in
  // ~/.cache/havel; these paths are for source resolution.
  {
    std::string stdlibPath;
    const char *envStdlib = std::getenv("HAVEL_STDLIB");
    if (envStdlib && envStdlib[0] != '\0') {
      stdlibPath = envStdlib;
    } else {
      auto exePath = Env::executable();
      if (!exePath.empty()) {
        stdlibPath =
            (std::filesystem::path(exePath).parent_path() / ".." / "modules" / "std").string();
      } else {
        stdlibPath = "./modules/std";
      }
    }
    bytecodeVM->moduleLoader().setStdlibPath(stdlibPath);
  }

  // HAVEL_MODULE_PATH: extra module search paths, colon-separated. The loader
  // scans its search paths in insertion order and takes the first match, so
  // these are added BEFORE the built-in roots below: a user's mymod.hv in
  // $HAVEL_MODULE_PATH shadows an identically named module in the installed
  // stdlib rather than the reverse. Entries are canonicalised when they resolve
  // and used verbatim when they do not, so a path that is created later still
  // works.
  if (const char *envModulePath = std::getenv("HAVEL_MODULE_PATH")) {
    std::stringstream mp(envModulePath);
    std::string entry;
    while (std::getline(mp, entry, ':')) {
      if (entry.empty()) continue;
      std::error_code ec;
      auto canonical = std::filesystem::weakly_canonical(entry, ec);
      bytecodeVM->moduleLoader().addSearchPath(ec ? entry : canonical.string());
    }
  }

  {
    auto exePath = Env::executable();
    if (!exePath.empty()) {
      auto modulesPath = std::filesystem::path(exePath).parent_path().parent_path() / "modules";
      if (std::filesystem::exists(modulesPath)) {
        // Add source directory search paths for hierarchical module resolution
        // These are needed for both self-hosted and native module resolution
        auto canonicalRoot = std::filesystem::canonical(modulesPath).string();
        bytecodeVM->moduleLoader().addSearchPath(canonicalRoot + "/lang");
        bytecodeVM->moduleLoader().addSearchPath(canonicalRoot + "/std");
        bytecodeVM->moduleLoader().addSearchPath(canonicalRoot + "/app");
        bytecodeVM->moduleLoader().addSearchPath(canonicalRoot);

        // Also add scripts directory as a search path for user scripts
        auto scriptsPath = std::filesystem::path(modulesPath).parent_path() / "scripts";
        if (std::filesystem::exists(scriptsPath)) {
          auto canonicalScripts = std::filesystem::canonical(scriptsPath).string();
          bytecodeVM->moduleLoader().addSearchPath(canonicalScripts);
        }

        // Add module .so paths for havel_mod_<name>.so discovery
        // Try sibling modules/ first (build-debug/modules/) then ../modules/
        auto siblingModulesDir = std::filesystem::path(exePath).parent_path() / "modules";
        if (std::filesystem::exists(siblingModulesDir)) {
          bytecodeVM->moduleLoader().addModuleSoPath(
              std::filesystem::canonical(siblingModulesDir).string());
        }
        auto modulesDir = std::filesystem::path(exePath).parent_path() / ".." / "modules";
        if (std::filesystem::exists(modulesDir)) {
          bytecodeVM->moduleLoader().addModuleSoPath(
              std::filesystem::canonical(modulesDir).string());
        }
        // System install: lib/havel/modules
        if (auto mpRoot = install_paths::modulePluginRoot(); !mpRoot.empty()) {
          bytecodeVM->moduleLoader().addModuleSoPath(mpRoot.string());
        }
      }
    }
  }

  // Create Modules
  modules_ = havel::createModules(*hostContext);
  hostContext->modules = modules_.get();
  havel::startup_timing_report("Modules-create", t);
  t = havel::startup_now();

  // Register stdlib + install (also flushes options_.host_functions
  // onto the VM and runs buildNamespaceGlobals before returning).
  modules_->install();
  havel::startup_timing_report("Modules-install", t);
  t = havel::startup_now();
  // NOTE: Modules::install() already flushes options_.host_functions
  // onto the same VM (hostContext->vm === bytecodeVM). The extra loop
  // here was a source of duplicate host function registrations.
  // Run VM setup callbacks on the bytecodeVM to register global objects (thread, channel, etc.)
  modules_->runVmSetupCallbacks(*bytecodeVM);
  havel::startup_timing_report("host-functions-register", t);
  t = havel::startup_now();

  scheduler = &compiler::Scheduler::instance();
  if (!scheduler) {
    throw std::runtime_error("Failed to create Scheduler");
  }
  scheduler->start();

  // EventQueue is created by ConcurrencyBridge during modules_->install()
  compiler::EventQueue *eventQueue = hostContext->eventQueue;
  if (!eventQueue) {
    throw std::runtime_error("Failed to get EventQueue from Modules");
  }

  // Create ExecutionEngine for main loop integration
  executionEngine =
      std::make_unique<compiler::ExecutionEngine>(bytecodeVM.get(), scheduler, eventQueue);
  if (!executionEngine) {
    throw std::runtime_error("Failed to create ExecutionEngine");
  }

  // Wire VM to WatcherRegistry and Scheduler for reactive when
  bytecodeVM->setWatcherRegistry(executionEngine->getWatcherRegistry());
  bytecodeVM->setScheduler(scheduler);

  // Synchronous hotkey condition re-evaluation on variable change
  bytecodeVM->setOnVarChangedSync([this](const std::string &var_name) {
    if (!scheduler || !bytecodeVM)
      return;
    auto *vm_ = bytecodeVM.get();
    // Fibers whose `when` condition transitioned on this change. Their
    // bodies run AFTER the conditional-hotkey grab re-eval below so a when
    // exit branch observes the post-transition grab/enabled state. Running
    // the bodies first showed a stale snapshot: the exit branch read
    // enabled=true grab=true and the flip only landed afterwards
    // (scripts/tests/test_when_exit_observes_ungrab.hv pins this ordering).
    std::vector<compiler::Fiber *> firedBodies;
    auto *watcherRegistry = executionEngine->getWatcherRegistry();
    if (watcherRegistry) {
      auto fired = watcherRegistry->onVariableChanged(
          var_name,
          [vm_, watcherRegistry](uint32_t wid) -> bool {
            const auto *w = watcherRegistry->getWatcher(wid);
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
            watcherRegistry->mergeDependencies(wid, newDeps);
            return result;
          },
          [vm_](uint32_t cleanup_func_id, uint32_t) {
            try {
              compiler::Value cleanup_func = compiler::Value::makeFunctionObjId(cleanup_func_id);
              vm_->call(cleanup_func, {});
            } catch (...) {
            }
          });
      firedBodies.assign(fired.begin(), fired.end());
    }
    scheduler->forEachConditionalHotkey([vm_, this, &var_name](compiler::Scheduler::Goroutine *g) {
      if (!g)
        return;
      // Conditional hotkeys park in one of two states:
      //   HotkeyWait+Suspended (never triggered yet, or non-conditional)
      //   HotkeyWait+Created (recycled after first trigger via
      //   ExecutionEngine::handleReturned so the condition check
      //   in pickNext re-evaluates on the next wake). Both must still
      //   re-evaluate the grab state here when one of their deps
      //   changes.
      auto st = g->state.load(std::memory_order_acquire);
      if (st != compiler::Scheduler::GoroutineState::Suspended &&
          st != compiler::Scheduler::GoroutineState::Created)
        return;
      if (g->suspension_reason.load(std::memory_order_acquire) !=
          compiler::Scheduler::SuspensionReason::HotkeyWait)
        return;
      // "__active_window__" is the focus-transition sentinel from the
      // periodic window poll: conditions that read window state record
      // only the static "window" namespace global, so match ALL
      // conditional hotkeys on this sentinel and let the live re-eval
      // decide.
      if (var_name != "__active_window__" &&
          (g->hotkey_condition_deps.empty() ||
           g->hotkey_condition_deps.count(var_name) == 0))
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
      // Union-merge: keep previously-tracked deps so short-circuited
      // branches' globals remain tracked across re-evaluations. A plain
      // replace drops un-evaluated-side globals once `||`/`&&` short-
      // circuits, after which their VAR_CHANGED events no longer
      // trigger re-eval (the condition goes stale).
      g->hotkey_condition_deps.insert(newDeps.begin(), newDeps.end());
      bool prev = g->hotkey_condition_last_result;
      g->hotkey_condition_last_result = conditionMet;
      if (prev == conditionMet)
        return;
      // Id-based, never alias: several `when` branches can register the
      // same key string (one goroutine each), so SetHotkeyGrab(alias)
      // would toggle the FIRST hotkey registered under that alias — a
      // different branch's grab. This path mirrored the re-eval code in
      // ExecutionEngine/HotkeyModule after they were fixed to route by
      // id; it must follow. hotkey_id is the HotkeyModule context id,
      // hotkey_os_id the IO-side registration id (0 = no OS grab).
      if (debugging::debug_var_changed) {
        ::havel::debug("[Havel] cond gid={} alias='{}' {}->{} osId={} grab={}",
                       g->id, g->hotkey_condition_alias, prev, conditionMet,
                       g->hotkey_os_id, conditionMet);
      }
      if (g->hotkey_os_id > 0) {
        if (hotkeyManager)
          hotkeyManager->SetHotkeyGrabById(g->hotkey_os_id, conditionMet);
      } else if (!g->hotkey_condition_alias.empty()) {
        if (hotkeyManager)
          hotkeyManager->SetHotkeyGrab(g->hotkey_condition_alias, conditionMet);
      }
      if (!g->hotkey_id.empty()) {
        ::havel::stdlib::HotkeyModule::setGrabById(*vm_, g->hotkey_id, conditionMet);
      } else if (!g->hotkey_condition_alias.empty()) {
        ::havel::stdlib::HotkeyModule::setGrab(*vm_, g->hotkey_condition_alias, conditionMet);
      }
    });

    // When-branch bodies run last: an exit branch observes the grab/enabled
    // state the re-eval above just applied. processSignalBindings keeps its
    // historical position relative to the bodies.
    for (auto *fiber : firedBodies) {
      if (fiber) {
        try {
          compiler::Value body_func =
              compiler::Value::makeFunctionObjId(fiber->current_function_id);
          vm_->call(body_func, {});
        } catch (...) {
        }
      }
    }
    if (watcherRegistry)
      vm_->processSignalBindings(var_name);
  });

  if (hotkeyManager) {
    hotkeyManager->setEventQueue(eventQueue);

    if (debugging::debug_io)
      debug("Reactive hotkey system initialized");
  }

  // Set HostBridge pointer on EventListener for timer checking
  if (io && io->GetEventListener()) {
    io->GetEventListener()->setModules(modules_.get());
    io->GetEventListener()->setDeferredSendFlush(
        [ioPtr = io.get()]() { ioPtr->FlushPendingSends(); });
    if (executionEngine) {
      io->GetEventListener()->setExecutionEngine(executionEngine.get());
      if (debugging::debug_io)
        debug("ExecutionEngine integrated into EventListener main loop");
    }
  }
#else
  info("Havel language disabled");
#endif
    // Hydrate the key table (modules/app/kymap.hv -> KeyMap::) as the last
    // Havel-init step, outside the #ifdef: all module installs are complete
    // here, so the module's allEntries() for-in sees fully-installed ambient
    // globals (called earlier inside the block it returned 325 keys via
    // keyCount but zero rows from allEntries). Without this, pipeline-loaded
    // modes that do not go through HavelEngine (REPL, script+repl, daemon)
    // run with an unhydrated KeyMap: hotkey registration falls back to raw X
    // keycodes where evdev codes belong, so physical key events never match
    // the binding and hotkeys never fire. HavelEngine::initializeFull calls
    // the same loader; this is the Havel-side equivalent the KeyMap.cpp
    // comment has claimed exists since the table moved out of C++.
#ifdef ENABLE_HAVEL_LANG
    // Register builtin prototypes (array.push, string.len, ...) on bytecodeVM
    // before ANY module body runs. execute() does this via
    // registerDefaultHostGlobals(), but the REPL / script+repl / daemon paths
    // use executePersistent(), which skips it. Without the registration every
    // method call made from a module body during hydration (e.g.
    // allEntries()'s result.push(...) in kymap.hv) falls into CALL_METHOD's
    // silent-null arm: the mutation vanishes without an error, the module
    // loads with empty data, and subscript ops keep working - which is why
    // the loss looked like a "state split" instead of a missing dispatch.
    // Idempotent: registerDefaultPrototypes() guards on prototypes_registered_.
    bytecodeVM->registerDefaultPrototypes();
    havel::loadKeyMapFromHavelModule(*bytecodeVM);
#endif
    if (WindowManagerDetector::IsX11()) {
      Display *display = DisplayManager::GetDisplay();
      if (!display) {
        // The session declares X11 but the server is unreachable (stale
        // DISPLAY after the desktop moved to Wayland, Xorg crashed, ...).
        // Throwing here killed REPL, script+repl and the daemon outright
        // — while the Wayland-session path (IsX11() false) already runs
        // full initialization with a null display as a supported state.
        // Degrade the same way: X11-bound features (window management,
        // X11 hotkey grabs, brightness) fail at their use sites; evdev
        // input and everything display-independent keep working.
        const char *declared = std::getenv("DISPLAY");
        warning("X11 display '{}' is unreachable — continuing without "
                "X11 (window management and X11 hotkey grabs disabled; "
                "unset DISPLAY or start Xorg to enable them)",
                declared ? declared : ":0");
      }
    }
    // Guard with the live singleton: main() runs runExitCleanups() after the
    // stack Havel instance is destroyed (destructor already ran cleanup()),
    // so a raw `this` capture would re-run cleanup on freed memory and
    // double-join the periodic timer thread.
    havel::registerExitCleanup([]() {
      if (auto *inst = Havel::getInstance()) {
        inst->performCleanup();
      }
    });
    // The C-ABI handle registry pins a reference per registered handle.
    // Release them at exit so they do not outlive the process.
    havel::registerExitCleanup([]() {
      havel::compiler::cleanupCApiHandleRegistry();
    });
    // The cached config paths are heap-allocated and live until the process
    // exits. Release them with the other exit cleanups.
    havel::registerExitCleanup([]() { HavelConfig_cleanupPaths(); });
    havel::startup_timing_report("Havel::initialize TOTAL", t0);
    if (Configs::Get().Get<bool>("Debug.AutoExit", false)) {
      std::thread([this]() {
        auto s = Configs::Get().Get<int>("Debug.AutoExitDelay", 15);
        std::this_thread::sleep_for(std::chrono::seconds(s));
        if (!Configs::Get().Get<bool>("Debug.AutoExit", false)) {
          return;
        }
        if (debugging::debug_io)
          debug("AutoExit enabled - exiting after {} seconds", s);
        this->exit();
      }).detach();
    }
  }

  void Havel::cleanup() noexcept {
    try {
      std::call_once(cleanupOnce, [this]() {
        if (debugging::debug_io)
          debug("Havel::cleanup() - starting cleanup");

        // Force save config before everything else
        try {
          Configs::Get().ForceSave();
          if (debugging::debug_io)
            debug("Havel::cleanup() - config saved");
        } catch (...) {
        }

        // Stop timer first
        stopPeriodicTimer();

        // Stop EventListener FIRST
        if (io && io->GetEventListener()) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - stopping EventListener");
          io->GetEventListener()->Stop();
        }

        // Destroy hotkeyManager
        if (hotkeyManager) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - destroying HotkeyManager");
          hotkeyManager->cleanup();
          hotkeyManager.reset();
        }

        // Stop ExecutionEngine and Scheduler BEFORE destroying VM
        if (executionEngine) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - shutting down ExecutionEngine");
          executionEngine->shutdown();
          executionEngine.reset();
        }
        auto &scheduler = compiler::Scheduler::instance();
        if (scheduler.isRunning()) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - stopping Scheduler");
          scheduler.stop();
        }

        // Destroy VM
        if (bytecodeVM) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - destroying VM");
          bytecodeVM.reset();
        }

        // Destroy Modules
        if (modules_) {
          if (debugging::debug_io)
            debug("Havel::cleanup() - destroying Modules");
          modules_->shutdown();
          // Delete the generic event bus (created with raw new in
          // Modules::initBridges). The full-Havel path has no HavelEngine
          // whose shutdown() would take that ownership (the minimal path's
          // HavelEngine::shutdown does it), so delete it here, after the
          // bridges that dispatch into it are gone and while the VM that
          // could still reach it is already destroyed. Without this the
          // REPL/needsUI full path leaks it: LeakSanitizer then symbolizes
          // the report (~16s with llvm-symbolizer) and exits 1, which made
          // every child-process REPL smoke test time out or fail.
          if (hostContext && hostContext->eventRuntime) {
            delete hostContext->eventRuntime;
            hostContext->eventRuntime = nullptr;
          }
          modules_.reset();
        }

        // Destroy other components
        if (automationManager) {
          automationManager.reset();
        }
        if (audioManager) {
          audioManager.reset();
        }
        if (windowManager) {
          windowManager.reset();
        }

        // Release ImageService handles (prevents leak when scripts don't call image.release)
        auto imgSvc = havel::host::ServiceRegistry::instance().get<havel::host::ImageService>();
        // Note: This runs in main binary, so ServiceRegistry singleton is correct here.
        if (imgSvc) {
          imgSvc->releaseAll();
        }

        // Destroy IO LAST
        if (io) {
          io->cleanup();
          io.reset();
        }

        DisplayManager::Close();

        if (debugging::debug_io)
          debug("Havel::cleanup() - cleanup complete");
      }); // std::call_once
    } catch (...) {
    }
  }

  void Havel::gracefulExit(int code, bool fromSignal) {
    havel::exit(fromSignal ? ExitReason::SignalInt : ExitReason::Normal, code);
  }

  void Havel::performCleanup() {
    if (shutdownRequested) {
      return;
    }
    shutdownRequested = true;
    info("Exit requested - starting graceful shutdown");

    if (io && io->GetEventListener()) {
      info("Stopping EventListener before exit...");
      io->GetEventListener()->Stop();
      info("EventListener stopped");
    }

    cleanup();
  }

  void Havel::exit() {
    performCleanup();
    havel::exit(ExitReason::Normal, 0);
  }

  void Havel::setShutdownCallback(std::function<void(int)> cb) {
    if (io && io->GetEventListener()) {
      io->GetEventListener()->SetShutdownCallback(std::move(cb));
    }
  }

  void Havel::setupSignalHandling() {
    try {
      // Set up fallback signal handlers for REPL mode
      if (!guiMode) {
        struct sigaction sa;
        sa.sa_flags = 0;
        sigemptyset(&sa.sa_mask);
        sa.sa_handler = [](int sig) {
          int code = (sig == SIGINT || sig == SIGTERM || sig == SIGQUIT) ? 0 : sig + 128;
          bool crash =
              (sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS || sig == SIGILL || sig == SIGFPE);
          havel::exit(crash            ? ExitReason::SignalCrash
                      : sig == SIGINT  ? ExitReason::SignalInt
                      : sig == SIGTERM ? ExitReason::SignalTerm
                      : sig == SIGQUIT ? ExitReason::SignalQuit
                      : sig == SIGHUP  ? ExitReason::SignalHup
                                       : ExitReason::Forced,
                      code);
        };
        sigaction(SIGINT, &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGQUIT, &sa, nullptr);
        sigaction(SIGHUP, &sa, nullptr);

        if (debugging::debug_io)
          debug("Signal handling initialized - fallback handlers for REPL mode");
      } else {
        if (debugging::debug_io)
          debug("Signal handling initialized - EventListener manages signals");
      }
    } catch (const std::exception &e) {
      throw std::runtime_error("Failed to set up signal handling: " + std::string(e.what()));
    }
  }

  void Havel::startPeriodicTimer() {
    timerRunning = true;
    timerThread = std::make_unique<std::thread>([this]() {
      while (timerRunning) {
        auto now = std::chrono::steady_clock::now();

        // Window check: detect active-window transitions and re-evaluate
        // conditional hotkeys whose conditions read window state.
        // `when window.title contains "x" { K => {...} }` compiles to a
        // condition closure whose dependency set records only the static
        // `window` namespace global — nothing ever stores to it, so the
        // dep-driven re-eval (onVariableChanged) never fires for focus
        // changes. Without this poll, grab state was frozen at the value
        // computed at registration.
        // Runs on the timer thread; the re-eval itself is deferred to the
        // VM thread (callFunctionSync from here would cross live VM
        // state, the window_goroutine_monitor wedge). emitVariableChanged
        // routes through setOnVarChangedSync, which re-evaluates
        // synchronously on the VM thread via the scheduler's deferred
        // queue.
        if (timerRunning &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastWindowCheck).count() >=
                WINDOW_CHECK_INTERVAL_MS) {
          if (timerRunning && hotkeyManager) {
            static uint64_t lastActiveWindow = 0;
            uint64_t active = 0;
            try {
              active = WindowManager::getActiveWindow();
            } catch (...) {
            }
            if (active != lastActiveWindow) {
              if (debugging::debug_var_changed) {
                ::havel::debug(
                    "[Havel] focus poll t={}us prev=0x{:x} cur=0x{:x}",
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count(),
                    lastActiveWindow, active);
              }
              lastActiveWindow = active;
              WindowManager::InvalidateActiveWindowCache();
              if (bytecodeVM && scheduler) {
                scheduler->deferToVM([vm = bytecodeVM.get()]() {
                  vm->emitVariableChanged("__active_window__");
                });
              }
            }
          }
          lastWindowCheck = now;
        }

        // Config check
        if (std::chrono::duration_cast<std::chrono::seconds>(now - lastCheck).count() >=
            CONFIG_CHECK_INTERVAL_S) {
          lastCheck = now;
        }

        // Wait for interval or stop signal
        std::unique_lock<std::mutex> lock(timerMutex);
        timerCv.wait_for(lock, std::chrono::milliseconds(PERIODIC_INTERVAL_MS),
                         [this]() { return !timerRunning.load(); });
      }
    });
  }

  void Havel::stopPeriodicTimer() {
    timerRunning = false;
    timerCv.notify_one();
    if (timerThread) {
      std::this_thread::sleep_for(std::chrono::milliseconds(PERIODIC_INTERVAL_MS + 50));
      if (timerThread->joinable()) {
        timerThread->join();
      } else {
        warn("Periodic timer thread already exited");
      }
    }
    timerThread.reset();
  }

  void Havel::runScript(const std::string &scriptFile) {
    // Script execution via VM
    if (!bytecodeVM) {
      throw std::runtime_error("VM not initialized");
    }
    // Implementation would call VM to execute script
    info("Running script: " + scriptFile);
  }

  void Havel::runREPL() {
    if (!bytecodeVM) {
      throw std::runtime_error("VM not initialized");
    }
    info("Starting REPL...");
    // REPL implementation would go here
  }

} // namespace havel
