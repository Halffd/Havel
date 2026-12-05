#include "Modules.hpp"
#include "../compiler/runtime/ConcurrencyBridge.hpp"
#include "../runtime/events/EventRuntime.hpp"
#include "../../host/module/ModularHostBridges.hpp"
#include "../../host/module/ExecutionPolicy.hpp"
#include "../../host/app/AppService.hpp"
#include "../../host/media/MediaService.hpp"
#include "../../host/ServiceRegistry.hpp"
#include "../compiler/vm/VMApi.hpp"
#include "../compiler/module/HavelAPI.hpp"
#include "../compiler/vm/ModuleCompilerHook.hpp"
#include "c/ModulePlugin.h"
#include "../../core/hotkey/HotkeyManager.hpp"
#include "../../extensions/HavelCAPI.h"
#include "../../modules/ffi/FFIModule.hpp"
#include "../../modules/config/ConfigModule.hpp"
// ffi module loaded via plugin
#include <algorithm>

namespace havel {

// The C API host side (HavelAPI.cpp/HavelValue.cpp) is compiled in again.
// api_register_function fills the registry that
// takeRegisteredExtensionFunctions (Modules::install) drains into the
// host-function table; UIManager hands toolkit plugins (qt/gtk) the real
// table at backend-creation time. extension.load still prefers native
// module plugins and loads C-ABI extensions without init.

using compiler::Value;
using compiler::ObjectRef;
using compiler::BytecodeChunk;

std::unique_ptr<Modules> createModules(const HostContext &ctx) {
    return std::make_unique<Modules>(ctx);
}

static std::string getTypeName(const Value &value) {
    if (value.isNull()) return "null";
    if (value.isBool()) return "bool";
    if (value.isInt()) return "int";
    if (value.isDouble()) return "float";
    if (value.isStringValId() || value.isStringId()) return "string";
    if (value.isArrayId()) return "array";
    if (value.isObjectId()) return "object";
    if (value.isSetId()) return "set";
    if (value.isEnumId()) return "enum";
    if (value.isRangeId()) return "range";
    if (value.isThreadId()) return "thread";
    if (value.isIntervalId()) return "interval";
    if (value.isTimeoutId()) return "timeout";
    if (value.isErrorId()) return "error";
    if (value.isFunctionObjId()) return "function";
    if (value.isClosureId()) return "closure";
    if (value.isHostFuncId()) return "function";
    if (value.isBoundMethodId()) return "function";
    if (value.isChannelId()) return "channel";
    if (value.isCoroutineId()) return "coroutine";
    return "unknown";
}

Modules::Modules(const HostContext &ctx)
    : ctx_(&ctx), policy_(compiler::ExecutionPolicy::DefaultPolicy()) {
    extensionLoader_ = std::make_unique<Loader>();
    initBridges();
}

Modules::Modules(const HostContext &ctx, const compiler::ExecutionPolicy &policy)
    : ctx_(&ctx), policy_(policy) {
    extensionLoader_ = std::make_unique<Loader>();
    initBridges();
}

Modules::~Modules() { shutdown(); }

void Modules::shutdown() {
    options_.host_functions.clear();
    vm_setup_callbacks_.clear();
    ioBridge_.reset();
    systemBridge_.reset();
    uiBridge_.reset();
    inputBridge_.reset();
    mediaBridge_.reset();
    audioBridge_.reset();
    displayBridge_.reset();
    configBridge_.reset();
    modeBridge_.reset();
    timerBridge_.reset();
    appBridge_.reset();
    concurrencyBridge_.reset();
    automationBridge_.reset();
    browserBridge_.reset();
    toolsBridge_.reset();
    eventBridge_.reset();
    extensionLoader_.reset();
}

compiler::EventQueue *Modules::eventQueue() const {
    return concurrencyBridge_ ? concurrencyBridge_->eventQueue() : nullptr;
}

void Modules::checkTimers() {
    if (concurrencyBridge_) concurrencyBridge_->checkTimers();
}

bool Modules::loadModule(const std::string &name) {
    if (!ctx_ || !ctx_->vm) return false;
    auto plugin = extensionLoader().loadModulePlugin(name);
    return plugin.has_value();
}

bool Modules::import(const std::string &importSpec) {
    if (!ctx_ || !ctx_->vm) return false;
    auto result = ctx_->vm->loadModule(importSpec);
    return !result.isNull();
}

void Modules::clearExtensionLoaderCache() {
    extensionLoader_->clearLoaded();
}

void Modules::initBridges() {
    ioBridge_ = std::make_unique<compiler::IOBridge>(ctx_);
    systemBridge_ = std::make_unique<compiler::SystemBridge>(ctx_);
    uiBridge_ = std::make_unique<compiler::UIBridge>(ctx_);
    inputBridge_ = std::make_unique<compiler::InputBridge>(ctx_);
    mediaBridge_ = std::make_unique<compiler::MediaBridge>(ctx_);
    audioBridge_ = std::make_unique<compiler::AudioBridge>(ctx_);
    displayBridge_ = std::make_unique<compiler::DisplayBridge>(ctx_);
    brightnessBridge_ = std::make_unique<compiler::BrightnessBridge>(ctx_);
    configBridge_ = std::make_unique<compiler::ConfigBridge>(ctx_);
    modeBridge_ = std::make_unique<compiler::ModeBridge>(ctx_);
    timerBridge_ = std::make_unique<compiler::TimerBridge>(ctx_);
    appBridge_ = std::make_unique<compiler::AppBridge>(ctx_);
    concurrencyBridge_ = std::make_unique<compiler::ConcurrencyBridge>(*ctx_);
    const_cast<HostContext &>(*ctx_).eventQueue = concurrencyBridge_->eventQueue();
    // Generic event bus: owned by the engine, created lazily here so the
    // EventBridge's host functions and the VM pump's dispatch() can reach it.
    // Engine's shutdown deletes it (unique_ptr-style ownership).
    if (!ctx_->eventRuntime) {
        const_cast<HostContext &>(*ctx_).eventRuntime = new compiler::EventRuntime();
    }
    if (ctx_->hotkeyManager) {
        ctx_->hotkeyManager->setEventQueue(concurrencyBridge_->eventQueue());
    }
    automationBridge_ = std::make_unique<compiler::AutomationBridge>(ctx_);
    browserBridge_ = std::make_unique<compiler::BrowserBridge>(ctx_);
    toolsBridge_ = std::make_unique<compiler::ToolsBridge>(ctx_);
    eventBridge_ = std::make_unique<compiler::EventBridge>(ctx_);
}

void Modules::installHostFunctions() {
    auto *vm = ctx_->vm;
    options_.host_functions.reserve(64);
    vm_setup_callbacks_.reserve(16);

    options_.host_functions["type"] = [this](const std::vector<Value> &args) {
        if (args.empty()) return Value::makeNull();
        const Value &v = args[0];
        auto ref = ctx_->vm->getHeap().allocateString(getTypeName(v));
        return Value::makeStringId(ref.id);
    };

    options_.host_functions["len"] = [this](const std::vector<Value> &args) {
    if (args.empty()) return Value::makeInt(0);
    return ctx_->vm->execLengthOp(args[0]);
  };

    ioBridge_->install(options_);
    systemBridge_->install(options_);
    uiBridge_->install(options_);
    inputBridge_->install(options_);
    mediaBridge_->install(options_);
    audioBridge_->install(options_);
    displayBridge_->install(options_);
    brightnessBridge_->install(options_);
    modeBridge_->install(options_);
    timerBridge_->install(options_);
    appBridge_->install(options_);
    concurrencyBridge_->install(options_);
    automationBridge_->install(options_);
    browserBridge_->install(options_);
    configBridge_->install(options_);
    toolsBridge_->install(options_);
    eventBridge_->install(options_);

    vm_setup_callbacks_.push_back([](compiler::VM &vm) {
        auto hotkeyObj = vm.createHostObject();
        for (const auto &name : {"register", "register_conditional", "trigger", "list"}) {
            std::string fn = std::string("hotkey.") + name;
            int idx = vm.getHostFunctionIndex(fn);
            if (idx >= 0) {
                vm.setHostObjectField(hotkeyObj, name, Value::makeHostFuncId(static_cast<uint32_t>(idx)));
            }
        }
        vm.setGlobal("hotkey", Value::makeObjectId(hotkeyObj.id));

        // Register global `channel` object with new, send, receive, close methods
        auto channelObj = vm.createHostObject();
        for (const auto &name : {"new", "send", "receive", "close"}) {
            std::string fn = std::string("channel.") + name;
            int idx = vm.getHostFunctionIndex(fn);
            if (idx >= 0) {
                vm.setHostObjectField(channelObj, name, Value::makeHostFuncId(static_cast<uint32_t>(idx)));
            }
        }
        vm.setGlobal("channel", Value::makeObjectId(channelObj.id));

        // Register global `thread` object with spawn, join, send, receive, running, pause, resume, stop methods
        auto threadObj = vm.createHostObject();
        for (const auto &name : {"spawn", "join", "send", "receive", "running", "pause", "resume", "stop"}) {
            std::string fn = std::string("thread.") + name;
            int idx = vm.getHostFunctionIndex(fn);
            if (idx >= 0) {
                vm.setHostObjectField(threadObj, name, Value::makeHostFuncId(static_cast<uint32_t>(idx)));
            }
        }
        vm.setGlobal("thread", Value::makeObjectId(threadObj.id));

        // Also register thread.spawn as global function for ThreadExpression (thread { ... })
        int spawnIdx = vm.getHostFunctionIndex("thread.spawn");
        if (spawnIdx >= 0) {
            vm.setGlobal("thread.spawn", Value::makeHostFuncId(static_cast<uint32_t>(spawnIdx)));
        }

    });

    options_.host_functions["extension.load"] =
        [this](const std::vector<Value> &args) -> Value {
            if (args.empty() || (!args[0].isStringValId() && !args[0].isStringId())) return Value::makeBool(false);
            auto name = ctx_->vm ? ctx_->vm->resolveStringKey(args[0]) : args[0].toString();
            auto *vm = ctx_->vm;
            if (!vm) return Value::makeBool(false);

            // Native module plugins (havel_mod_<name>.so) register through
            // the VM's own VMApi and set their global object - the working
            // path, so prefer them and return that object. C-ABI extensions
            // (havel_extension_init) would receive the zero-initialized API
            // table from the old getHavelAPI stub (the C API host side is
            // not compiled) and segfaulted on the first
            // api->register_function call, so never hand a stub API to a
            // C-ABI init.
            auto globalIt = vm->getGlobals().find(name);
            if (!(globalIt != vm->getGlobals().end() && globalIt->second.isObjectId())) {
                if (auto plugin = extensionLoader_->loadModulePlugin(name)) {
                    compiler::VMApi api(*vm);
                    plugin->register_fn(static_cast<void *>(&api));
                    globalIt = vm->getGlobals().find(name);
                }
            }
            if (globalIt != vm->getGlobals().end() && globalIt->second.isObjectId()) {
                return globalIt->second;
            }
            // C-ABI extension fallback: load WITHOUT calling init - a stub
            // API would crash it. The extension loads inertly; its
            // functions stay unreachable until the C API host side is
            // implemented.
            extensionLoader_->loadExtensionWithInit(name, nullptr);
            return Value(extensionLoader_->isLoaded(name));
        };
    options_.host_functions["extension.isLoaded"] =
        [this](const std::vector<Value> &args) {
            if (args.empty() || (!args[0].isStringValId() && !args[0].isStringId())) return Value::makeBool(false);
            auto name = ctx_->vm ? ctx_->vm->resolveStringKey(args[0]) : args[0].toString();
            return Value(extensionLoader_->isLoaded(name));
        };
    options_.host_functions["extension.list"] =
        [this](const std::vector<Value> &) {
            auto names = extensionLoader_->getLoadedExtensions();
            auto *vm = ctx_->vm;
            if (!vm) return Value::makeNull();
            auto arr = vm->createHostArray();
            for (const auto &name : names) {
                // Push the actual extension name - the old code discarded it
                // ((void)name) and pushed null for every entry.
                auto ref = vm->createRuntimeString(name);
                vm->pushHostArrayValue(arr, Value::makeStringId(ref.id));
            }
            return Value::makeArrayId(arr.id);
        };
    options_.host_functions["extension.addSearchPath"] =
        [this](const std::vector<Value> &args) {
            if (args.empty() || (!args[0].isStringValId() && !args[0].isStringId())) return Value::makeBool(false);
            extensionLoader_->addSearchPath(ctx_->vm ? ctx_->vm->resolveStringKey(args[0]) : args[0].toString());
            return Value::makeBool(true);
        };

    auto isCallable = [](const Value &v) {
        return v.isHostFuncId() || v.isClosureId() || v.isFunctionObjId();
    };

    options_.host_functions["any"] = [this, isCallable](const std::vector<Value> &args) {
        if (args.size() < 2 || !isCallable(args[1])) return Value::makeBool(false);
        auto iterRef = ctx_->vm->createIterator(args[0]);
        while (true) {
            auto result = ctx_->vm->iteratorNext(iterRef);
            if (!result.isObjectId()) return Value::makeBool(false);
            auto resultObjRef = compiler::ObjectRef{result.asObjectId(), true};
            auto doneVal = ctx_->vm->getHostObjectField(resultObjRef, "done");
            if (doneVal.isBool() && doneVal.asBool()) return Value::makeBool(false);
            auto valueVal = ctx_->vm->getHostObjectField(resultObjRef, "second");
            auto predResult = ctx_->vm->callFunction(args[1], {valueVal});
            if (predResult.isBool() && predResult.asBool()) return Value::makeBool(true);
            if (predResult.isInt() && predResult.asInt() != 0) return Value::makeBool(true);
        }
    };

    options_.host_functions["all"] = [this, isCallable](const std::vector<Value> &args) {
        if (args.size() < 2 || !isCallable(args[1])) return Value::makeBool(false);
        auto iterRef = ctx_->vm->createIterator(args[0]);
        bool found_any = false;
        while (true) {
            auto result = ctx_->vm->iteratorNext(iterRef);
            if (!result.isObjectId()) break;
            auto resultObjRef = compiler::ObjectRef{result.asObjectId(), true};
            auto doneVal = ctx_->vm->getHostObjectField(resultObjRef, "done");
            if (doneVal.isBool() && doneVal.asBool()) break;
            auto valueVal = ctx_->vm->getHostObjectField(resultObjRef, "second");
            found_any = true;
            auto predResult = ctx_->vm->callFunction(args[1], {valueVal});
            bool isTruthy = (predResult.isBool() && predResult.asBool()) ||
                            (predResult.isInt() && predResult.asInt() != 0);
            if (!isTruthy) return Value::makeBool(false);
        }
        return Value::makeBool(found_any);
    };

    // eval() is NOT registered here. The VM registers it in
    // VM::registerDefaultHostFunctions (VMHostFunctions.cpp), and that
    // implementation is the one that must run:
    //
    //  - It compiles through the full pipeline (module loading, type check,
    //    name resolution), not the bare Module compile mode.
    //  - It preserves the calling frame's stack/locals/frames, so an eval
    //    from inside a script does not wipe the caller's execution context.
    //  - It reports compile and runtime errors instead of swallowing them
    //    into a bare null.
    //
    // The bridge copy that used to live here called VM::execute(), which
    // resets the operand stack, locals and frame arena - destroying the
    // live frame that called eval. The script then died silently: no
    // output after the eval call, no error, exit code 0. Registering it
    // here also OVERWROTE the VM's own registration, because
    // installHostFunctions() runs after the VM constructor's
    // registerDefaultHostFunctions().
    //
    // One implementation, one place: the VM's.

    options_.host_functions["inspect"] = [this](const std::vector<Value> &args) {
        if (args.empty() || !ctx_ || !ctx_->vm) return Value::makeNull();
        auto ref = ctx_->vm->getHeap().allocateString(getTypeName(args[0]));
        return Value::makeStringId(ref.id);
    };

    options_.host_functions["prototypes"] = [this](const std::vector<Value> &args) {
        if (args.empty() || !ctx_ || !ctx_->vm) return Value::makeNull();
        auto arrRef = ctx_->vm->getHeap().allocateArray();
        auto *arr = ctx_->vm->getHeap().array(arrRef.id);
        if (!args[0].isObjectId()) return Value::makeArrayId(arrRef.id);
        auto *obj = ctx_->vm->getHeap().object(args[0].asObjectId());
        while (obj) {
            auto *nameVal = obj->get("__name");
            if (nameVal && nameVal->isStringId()) {
                arr->push_back(*nameVal);
            } else {
                arr->push_back(Value::makeStringId(ctx_->vm->getHeap().allocateString("<anonymous>").id));
            }
            compiler::GCHeap::ObjectEntry *next = nullptr;
            auto *protoVal = obj->get("__proto");
            if (protoVal && protoVal->isObjectId()) next = ctx_->vm->getHeap().object(protoVal->asObjectId());
            if (!next) {
                auto *parentVal = obj->get("__class");
                if (!parentVal) parentVal = obj->get("__parent");
                if (!parentVal) parentVal = obj->get("__struct");
                if (parentVal && parentVal->isObjectId()) next = ctx_->vm->getHeap().object(parentVal->asObjectId());
            }
            obj = next;
        }
        return Value::makeArrayId(arrRef.id);
    };

    options_.host_functions["proto"] = [this](const std::vector<Value> &args) {
        if (args.size() < 2 || !ctx_ || !ctx_->vm) return Value::makeNull();
        if (!args[0].isObjectId()) return args[0];
        ctx_->vm->getHeap().object(args[0].asObjectId())->set("__proto", args[1]);
        return args[0];
    };
    options_.host_functions["getproto"] = [this](const std::vector<Value> &args) {
        if (args.empty() || !ctx_ || !ctx_->vm || !args[0].isObjectId()) return Value::makeNull();
        auto *obj = ctx_->vm->getHeap().object(args[0].asObjectId());
        if (!obj) return Value::makeNull();
        auto *protoVal = obj->get("__proto");
        return protoVal ? *protoVal : Value::makeNull();
    };
    options_.host_functions["setproto"] = [this](const std::vector<Value> &args) {
        if (args.size() < 2 || !ctx_ || !ctx_->vm) return Value::makeNull();
        if (!args[0].isObjectId()) return args[0];
        ctx_->vm->getHeap().object(args[0].asObjectId())->set("__proto", args[1]);
        return args[0];
    };

    options_.host_functions["caller"] = [this](const std::vector<Value> &args) {
        if (!ctx_ || !ctx_->vm) return Value::makeNull();
        int depth = (!args.empty() && args[0].isInt()) ? static_cast<int>(args[0].asInt()) : 0;
        auto info = ctx_->vm->getCallerInfo(depth);
        auto objRef = ctx_->vm->getHeap().allocateObject();
        auto *obj = ctx_->vm->getHeap().object(objRef.id);
        obj->set("function", Value::makeStringId(ctx_->vm->getHeap().allocateString(info.function).id));
        obj->set("line", Value::makeInt(static_cast<int64_t>(info.line)));
        obj->set("column", Value::makeInt(static_cast<int64_t>(info.column)));
        obj->set("file", Value::makeStringId(ctx_->vm->getHeap().allocateString(info.file).id));
        return Value::makeObjectId(objRef.id);
    };

    options_.host_functions["defun"] = [this](const std::vector<Value> &args) {
        if (args.size() < 3 || !ctx_ || !ctx_->vm) return Value::makeNull();
        std::string typeName = ctx_->vm->resolveStringKey(args[0]);
        std::string methodName = ctx_->vm->resolveStringKey(args[1]);
        if (typeName.empty() || methodName.empty()) return Value::makeNull();
        Value fn = args[2];
        const compiler::BytecodeChunk *fnChunk = ctx_->vm->getCurrentChunk();
        std::string fullName = typeName + "." + methodName;
        uint32_t funcIdx = ctx_->vm->getHostFunctionIndex(fullName);
        options_.host_functions[fullName] = [this, fn, fnChunk](const std::vector<Value> &callArgs) {
            if (!ctx_ || !ctx_->vm) return Value::makeNull();
            try {
                const auto *savedChunk = ctx_->vm->getCurrentChunk();
                ctx_->vm->setCurrentChunk(fnChunk);
                auto result = ctx_->vm->call(fn, callArgs);
                ctx_->vm->setCurrentChunk(savedChunk);
                return result;
            } catch (...) {
                return Value::makeNull();
            }
        };
        ctx_->vm->registerPrototypeMethod(typeName, methodName, funcIdx);
        return Value::makeBool(true);
    };

    options_.host_functions["del"] = [this](const std::vector<Value> &args) {
        if (args.size() < 2 || !ctx_ || !ctx_->vm) return Value::makeNull();
        if (args[0].isObjectId() && args[1].isStringValId()) {
            auto *obj = ctx_->vm->getHeap().object(args[0].asObjectId());
            if (obj) {
                std::string key = ctx_->vm->resolveStringKey(args[1]);
                if (!key.empty()) {
                    obj->erase(key);
                    return Value::makeBool(true);
                }
            }
        }
        return Value::makeBool(false);
    };

    options_.host_functions["implements"] = [](const std::vector<Value> &) {
        return Value::makeBool(false);
    };
}

void Modules::installStdLib() {
    auto &vm = *ctx_->vm;
    compiler::VMApi api(vm);
    api.serviceRegistry = &host::ServiceRegistry::instance();
    vm.setServiceRegistry(&host::ServiceRegistry::instance());
    vm.setPluginLoader(extensionLoader_.get());

    extensionLoader_->addModulePaths();

    auto available = extensionLoader_->scanModules();

    for (auto &mod : available) {
        if (mod.eager) {
            auto plugin = extensionLoader_->loadModulePlugin(mod.name);
            if (plugin) {
                // The scope tells the VM that the objects the plugin
                // publishes are that module's namespace: an unknown member
                // on them raises instead of resolving to null.
                compiler::VM::HostModuleScope scope(vm, mod.name);
                plugin->register_fn(static_cast<void *>(&api));
            }
        } else {
            std::string modName = mod.name;
            vm.registerLazyModule(modName, [this, modName](compiler::VMApi &a) {
                auto plugin = extensionLoader_->loadModulePlugin(modName);
                if (plugin) {
                    compiler::VM::HostModuleScope scope(a.vm(), modName);
                    plugin->register_fn(static_cast<void *>(&a));
                }
            }, mod.aliases);
        }
    }

    }

  void Modules::install(InstallProfile profile, bool eagerBridges) {
    profile_ = profile;

    installStdLib();
    installHostFunctions();

    // Drain extension functions registered through the C ABI
    // (havel_toolkit_qt/gtk plugins register via the global HavelAPI table
    // at backend-creation time). Without this drain the registry contents
    // never reach the VM and the qt.*/gtk.* namespaces stay empty.
    for (auto &[name, fn] : compiler::takeRegisteredExtensionFunctions(
             ctx_ ? ctx_->vm : nullptr)) {
      if (options_.host_functions.find(name) ==
          options_.host_functions.end()) {
        options_.host_functions[name] = std::move(fn);
      }
    }

    // Register host functions on the VM before vm_setup_callbacks run.
    // vm_setup_callbacks (e.g. hotkey object wiring) call getHostFunctionIndex
    // to resolve function names to indices - this requires the functions to
    // already be registered on the VM. Without this, hotkey.list() etc. are
    // never set on the hotkey global object.
    for (const auto &[name, fn] : options_.host_functions) {
        ctx_->vm->registerHostFunction(name, fn);
    }
    ctx_->vm->buildNamespaceGlobals();
    // Bridge initializer: shapes namespace objects (io/keyboard/devices/mouse).
    // Runs after the flattener (which merges fields from host_function names)
    // and is re-registered so pipeline executions re-run it after execute()'s
    // registerDefaultHostGlobals call.
    if (options_.system_object_initializer) {
        options_.system_object_initializer(ctx_->vm);
        ctx_->vm->setSystemObjectInitializer(options_.system_object_initializer);
    }

    ctx_->vm->registerPrototypeMethodByName("channel", "receive", "channel.receive");
    ctx_->vm->registerPrototypeMethodByName("channel", "close", "channel.close");
    ctx_->vm->registerPrototypeMethodByName("thread", "send", "thread.send");
    ctx_->vm->registerPrototypeMethodByName("thread", "join", "thread.join");
    ctx_->vm->registerPrototypeMethodByName("thread", "pause", "thread.pause");
    ctx_->vm->registerPrototypeMethodByName("thread", "resume", "thread.resume");
    ctx_->vm->registerPrototypeMethodByName("thread", "running", "thread.running");
    ctx_->vm->registerPrototypeMethodByName("interval", "pause", "interval.pause");
    ctx_->vm->registerPrototypeMethodByName("interval", "resume", "interval.resume");
    ctx_->vm->registerPrototypeMethodByName("interval", "stop", "interval.stop");
    ctx_->vm->registerPrototypeMethodByName("timeout", "cancel", "timeout.cancel");
    ctx_->vm->registerPrototypeMethodByName("timeout", "stop", "timeout.stop");
    ctx_->vm->registerPrototypeMethodByName("waitgroup", "add", "waitgroup.add");
    ctx_->vm->registerPrototypeMethodByName("waitgroup", "done", "waitgroup.done");
    ctx_->vm->registerPrototypeMethodByName("waitgroup", "wait", "waitgroup.wait");

for (auto &setupFn : vm_setup_callbacks_) {
        setupFn(*ctx_->vm);
    }
}

void Modules::runVmSetupCallbacks(compiler::VM &vm) {
    for (auto &setupFn : vm_setup_callbacks_) {
        setupFn(vm);
    }
}

} // namespace havel
