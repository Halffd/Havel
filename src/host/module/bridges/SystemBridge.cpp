// SystemBridge implementation - extracted from ModularHostBridges.cpp when
// the file was split per-domain. No behavior change.

#include "../ModularHostBridges.hpp"
#include "BridgesInternal.hpp"

namespace havel::compiler {
void SystemBridge::install(PipelineOptions &options) {
  // Register internal function handlers
  options.host_functions["system.detect"] = [ctx = ctx_](const auto &args) {
    return handleSystemDetect(args, ctx);
  };
  options.host_functions["system.hardware"] = [ctx = ctx_](const auto &args) {
    return handleSystemHardware(args, ctx);
  };

  // Create system objects and extension object via initializer
  // This runs after all host functions are registered
  options.system_object_initializer = [](compiler::VM *vm) {
    // System object - merge into an existing global when present (VM's
    // registerDefaultHostGlobals adds gc/gcStats to it; replacing here would
    // wipe them and break system.gcStats()).
    uint32_t sysDetectIdx = vm->getHostFunctionIndex("system.detect");
    uint32_t sysHwIdx = vm->getHostFunctionIndex("system.hardware");
    const auto &allGlobals = vm->getAllGlobals();
    auto sysIt = allGlobals.find("system");
    if (sysIt != allGlobals.end() && sysIt->second.isObjectId()) {
      ObjectRef sysRef{sysIt->second.asObjectId(), true};
      auto detect = vm->getHostObjectField(sysRef, "detect");
      if (detect.isHostFuncId() || detect.isNull()) {
        vm->setHostObjectField(sysRef, "detect", Value::makeHostFuncId(sysDetectIdx));
      }
      auto hardware = vm->getHostObjectField(sysRef, "hardware");
      if (hardware.isHostFuncId() || hardware.isNull()) {
        vm->setHostObjectField(sysRef, "hardware", Value::makeHostFuncId(sysHwIdx));
      }
      // The object was published before the bridge ran; mark the existing
      // global so an unknown member on it raises instead of resolving to
      // null.
      vm->markModuleNamespace(sysIt->second);
    } else {
      auto systemObj = vm->createHostObject();
      auto systemObjGuard = vm->makeRoot(Value::makeObjectId(systemObj.id));
      vm->setHostObjectField(systemObj, "detect", Value::makeHostFuncId(sysDetectIdx));
      vm->setHostObjectField(systemObj, "hardware", Value::makeHostFuncId(sysHwIdx));
      vm->setModuleNamespace("system", Value::makeObjectId(systemObj.id));
    }

    // Process object - merge into an existing global when present. The
    // sys stdlib plugin builds a `process` object from __proc.* functions
    // (including getState/sendSignal and the SIG* constants). Replacing it
    // here (the old behavior) silently discarded those fields whenever the
    // initializer ran after plugin registration - a hotkey script calling
    // process.getState() then no-opped with no error. Mirror the `system`
    // merge above: fill only missing or host-function slots.
    auto procIt = allGlobals.find("process");
    bool hasExistingProc = procIt != allGlobals.end() && procIt->second.isObjectId();
    compiler::ObjectRef procObj{};
    if (hasExistingProc) {
      procObj = ObjectRef{procIt->second.asObjectId(), true};
    } else {
      auto created = vm->createHostObject();
      // Keep the fresh object rooted until setGlobal below.
      auto procObjGuard = vm->makeRoot(Value::makeObjectId(created.id));
      (void)procObjGuard;
      procObj = created;
    }
    // Fill a field only when the slot is empty or holds a host function
    // reference (same contract as buildNamespaceGlobals' merge), so int
    // constants (SIGSTOP, ...) from the stdlib object are never clobbered.
    auto setProcField = [&](const char *name, Value v) {
      auto existing = vm->getHostObjectField(procObj, name);
      if (existing.isHostFuncId() || existing.isNull()) {
        vm->setHostObjectField(procObj, name, std::move(v));
      }
    };
    // Bridge-owned process.* host functions.
    setProcField("find", Value::makeHostFuncId(vm->getHostFunctionIndex("process.find")));
    setProcField("exists", Value::makeHostFuncId(vm->getHostFunctionIndex("process.exists")));
    setProcField("kill", Value::makeHostFuncId(vm->getHostFunctionIndex("process.kill")));
    setProcField("nice", Value::makeHostFuncId(vm->getHostFunctionIndex("process.nice")));
    setProcField("run", Value::makeHostFuncId(vm->getHostFunctionIndex("process.run")));
    setProcField("runDetached",
                 Value::makeHostFuncId(vm->getHostFunctionIndex("process.runDetached")));
    // Cross-module functions from the sys stdlib plugin. Guarded: the
    // plugin may not be loaded in every embedding. (The old code used
    // getHostFunctionIndex("process.spawn") etc., which registered PHANTOM
    // names - indices with no implementation - when only the __proc.*
    // originals exist.)
    auto wireProcFn = [&](const char *field, const char *hostName) {
      if (vm->hasHostFunction(hostName)) {
        setProcField(field, Value::makeHostFuncId(vm->getHostFunctionIndex(hostName)));
      }
    };
    wireProcFn("spawn", "__proc.spawn");
    wireProcFn("wait", "__proc.wait");
    wireProcFn("killObj", "__proc.killObj");
    wireProcFn("exit", "sys.exit");
    wireProcFn("pid", "__proc.pid");
    wireProcFn("ppid", "__proc.ppid");
    wireProcFn("getState", "__proc.getState");
    // sendSignal is the same contract as process.kill (PID + name-or-raw
    // signum); the stdlib exposes both names, so mirror it here.
    wireProcFn("sendSignal", "__proc.kill");
#ifndef _WIN32
    setProcField("SIGKILL", Value::makeInt(SIGKILL));
    setProcField("SIGTERM", Value::makeInt(SIGTERM));
    setProcField("SIGHUP", Value::makeInt(SIGHUP));
    setProcField("SIGINT", Value::makeInt(SIGINT));
    setProcField("SIGSTOP", Value::makeInt(SIGSTOP));
    setProcField("SIGCONT", Value::makeInt(SIGCONT));
#else
    setProcField("SIGKILL", Value::makeInt(9));
    setProcField("SIGTERM", Value::makeInt(15));
    setProcField("SIGHUP", Value::makeInt(1));
    setProcField("SIGINT", Value::makeInt(2));
    setProcField("SIGSTOP", Value::makeInt(19));
    setProcField("SIGCONT", Value::makeInt(18));
#endif
    if (!hasExistingProc) {
      vm->setModuleNamespace("process", Value::makeObjectId(procObj.id));
    } else {
      // The sys stdlib plugin published this object first; the bridge only
      // fills in missing fields. Mark the existing global as a namespace so
      // an unknown member on it raises instead of resolving to null.
      vm->markModuleNamespace(procIt->second);
    }

    // Extension object
    auto extensionObj = vm->createHostObject();
    auto extensionObjGuard = vm->makeRoot(Value::makeObjectId(extensionObj.id));
    vm->setHostObjectField(extensionObj, "load",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("extension.load")));
    vm->setHostObjectField(extensionObj, "isLoaded",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("extension.isLoaded")));
    vm->setHostObjectField(extensionObj, "list",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("extension.list")));
    vm->setHostObjectField(
        extensionObj, "addSearchPath",
        Value::makeHostFuncId(vm->getHostFunctionIndex("extension.addSearchPath")));
    vm->setModuleNamespace("extension", Value::makeObjectId(extensionObj.id));

    // Mouse object
    auto mouseObj = vm->createHostObject();
    auto mouseObjGuard = vm->makeRoot(Value::makeObjectId(mouseObj.id));
    vm->setHostObjectField(mouseObj, "click",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.click")));
    vm->setHostObjectField(mouseObj, "down",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.down")));
    vm->setHostObjectField(mouseObj, "up",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.up")));
    vm->setHostObjectField(mouseObj, "move",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.move")));
    vm->setHostObjectField(mouseObj, "moveRel",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.moveRel")));
    vm->setHostObjectField(mouseObj, "scroll",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.scroll")));
    vm->setHostObjectField(mouseObj, "pos",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.pos")));
    vm->setHostObjectField(mouseObj, "setSpeed",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.setSpeed")));
    vm->setHostObjectField(mouseObj, "setAccel",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.setAccel")));
    vm->setHostObjectField(mouseObj, "setDPI",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.setDPI")));
    vm->setHostObjectField(mouseObj, "state",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io._mouseState")));
    vm->setHostObjectField(mouseObj, "lastButton",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.lastButton")));
    vm->setHostObjectField(
        mouseObj, "lastState",
        Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.lastButtonState")));
    vm->setHostObjectField(mouseObj, "buttons",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.buttons")));
    vm->setHostObjectField(mouseObj, "scroll",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.scroll")));
    vm->setHostObjectField(mouseObj, "reset",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.releaseAll")));
    vm->setModuleNamespace("mouse", Value::makeObjectId(mouseObj.id));

    // IO object - pure send/receive verbs plus clipboard and executor control.
    // Keyboard state queries live on the `keyboard` object, input-device
    // management on `devices`, and mouse ops on `mouse` (io used to carry
    // duplicates of all three surfaces).
    auto ioObj = vm->createHostObject();
    auto ioObjGuard = vm->makeRoot(Value::makeObjectId(ioObj.id));
    vm->setHostObjectField(ioObj, "send",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.send")));
    vm->setHostObjectField(ioObj, "sendKey",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.sendKey")));
    vm->setHostObjectField(ioObj, "sendText",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.sendText")));
    vm->setHostObjectField(ioObj, "wait",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.wait")));
    vm->setHostObjectField(ioObj, "sendModifiers",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.sendModifiers")));
    vm->setHostObjectField(ioObj, "suspend",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("suspend")));
    vm->setHostObjectField(ioObj, "getClipboard",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.getClipboard")));
    vm->setHostObjectField(ioObj, "getExecutorMode",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.getExecutorMode")));
    vm->setHostObjectField(ioObj, "setExecutorMode",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.setExecutorMode")));
    vm->setModuleNamespace("io", Value::makeObjectId(ioObj.id));

    // Keyboard object: key state queries and lock-key control.
    auto keyboardObj = vm->createHostObject();
    auto keyboardObjGuard = vm->makeRoot(Value::makeObjectId(keyboardObj.id));
    vm->setHostObjectField(keyboardObj, "getKey",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.getKey")));
    vm->setHostObjectField(keyboardObj, "isKeyPressed",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.isKeyPressed")));
    vm->setHostObjectField(keyboardObj, "state",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("io.state")));
    vm->setHostObjectField(keyboardObj, "keys",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.keys")));
    vm->setHostObjectField(keyboardObj, "lastKey",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.lastKey")));
    vm->setHostObjectField(keyboardObj, "lastKeys",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.lastKeys")));
    vm->setHostObjectField(keyboardObj, "lastState",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.lastState")));
    vm->setHostObjectField(keyboardObj, "modifiers",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.modifiers")));
    vm->setHostObjectField(
        keyboardObj, "lastModifiers",
        Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.lastModifiers")));
    vm->setHostObjectField(keyboardObj, "locks",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.locks")));
    vm->setHostObjectField(keyboardObj, "lastLocks",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.lastLocks")));
    vm->setHostObjectField(keyboardObj, "setLock",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.setLock")));
    vm->setHostObjectField(keyboardObj, "reset",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.reset")));
    vm->setHostObjectField(keyboardObj, "block_input",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("keyboard.block_input")));
    vm->setModuleNamespace("keyboard", Value::makeObjectId(keyboardObj.id));

    // Devices object: input device enumeration and routing.
    auto devicesObj = vm->createHostObject();
    auto devicesObjGuard = vm->makeRoot(Value::makeObjectId(devicesObj.id));
    vm->setHostObjectField(devicesObj, "setDevice",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("devices.add")));
    vm->setHostObjectField(devicesObj, "device",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("devices.list")));
    vm->setHostObjectField(devicesObj, "lastDevice",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("devices.lastDevice")));
    vm->setModuleNamespace("devices", Value::makeObjectId(devicesObj.id));

    // altTab object
    auto altTabObj = vm->createHostObject();
    auto altTabObjGuard = vm->makeRoot(Value::makeObjectId(altTabObj.id));
    vm->setHostObjectField(altTabObj, "show",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._show")));
    vm->setHostObjectField(altTabObj, "hide",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._hide")));
    vm->setHostObjectField(altTabObj, "toggle",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._toggle")));
    vm->setHostObjectField(altTabObj, "next",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._next")));
    vm->setHostObjectField(altTabObj, "prev",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._prev")));
    vm->setHostObjectField(altTabObj, "select",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._select")));
    vm->setHostObjectField(altTabObj, "refresh",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._refresh")));
    vm->setHostObjectField(altTabObj, "getWindows",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._getWindows")));
    vm->setHostObjectField(
        altTabObj, "getWindowCount",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._getWindowCount")));
    vm->setHostObjectField(
        altTabObj, "setThumbnailSize",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._setThumbnailSize")));
    vm->setHostObjectField(
        altTabObj, "getThumbnailWidth",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._getThumbnailWidth")));
    vm->setHostObjectField(
        altTabObj, "getThumbnailHeight",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._getThumbnailHeight")));
    vm->setHostObjectField(
        altTabObj, "setMaxVisibleWindows",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._setMaxVisibleWindows")));
    vm->setHostObjectField(
        altTabObj, "getMaxVisibleWindows",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._getMaxVisibleWindows")));
    vm->setHostObjectField(
        altTabObj, "setAnimationsEnabled",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._setAnimationsEnabled")));
    vm->setHostObjectField(
        altTabObj, "isAnimationsEnabled",
        Value::makeHostFuncId(vm->getHostFunctionIndex("altTab._isAnimationsEnabled")));
    vm->setModuleNamespace("altTab", Value::makeObjectId(altTabObj.id));

    // automation object
    auto automationObj = vm->createHostObject();
    auto automationObjGuard = vm->makeRoot(Value::makeObjectId(automationObj.id));
    vm->setHostObjectField(
        automationObj, "createAutoClicker",
        Value::makeHostFuncId(vm->getHostFunctionIndex("automation.createAutoClicker")));
    vm->setHostObjectField(
        automationObj, "createAutoRunner",
        Value::makeHostFuncId(vm->getHostFunctionIndex("automation.createAutoRunner")));
    vm->setHostObjectField(
        automationObj, "createAutoKeyPresser",
        Value::makeHostFuncId(vm->getHostFunctionIndex("automation.createAutoKeyPresser")));
    vm->setHostObjectField(automationObj, "hasTask",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("automation.hasTask")));
    vm->setHostObjectField(
        automationObj, "removeTask",
        Value::makeHostFuncId(vm->getHostFunctionIndex("automation.removeTask")));
    vm->setHostObjectField(automationObj, "stopAll",
                           Value::makeHostFuncId(vm->getHostFunctionIndex("automation.stopAll")));
    vm->setHostObjectField(
        automationObj, "getTaskNames",
        Value::makeHostFuncId(vm->getHostFunctionIndex("automation.getTaskNames")));
    vm->setModuleNamespace("automation", Value::makeObjectId(automationObj.id));
    vm->setModuleNamespace("automation", Value::makeObjectId(automationObj.id));
    vm->setGlobal("scroll", Value::makeHostFuncId(vm->getHostFunctionIndex("mouse.scroll")));
  };

  options.host_functions["runOnce"] =
      [ctx = ctx_,
       seen = std::make_shared<std::pair<std::mutex, std::unordered_set<std::string>>>()](
          const std::vector<Value> &args) -> Value {
    if (args.size() < 2) {
      return Value::makeBool(false);
    }
    auto *vm = static_cast<compiler::VM *>(ctx ? ctx->vm : nullptr);
    if (!vm) {
      return Value::makeBool(false);
    }
    std::string id, command;
    if (args[0].isStringValId() || args[0].isStringId()) {
      id = vm->resolveStringKey(args[0]);
    } else {
      return Value::makeBool(false);
    }
    if (args[1].isStringValId() || args[1].isStringId()) {
      command = vm->resolveStringKey(args[1]);
    } else {
      return Value::makeBool(false);
    }
    {
      std::lock_guard<std::mutex> lock(seen->first);
      if (seen->second.count(id) > 0) {
        return Value::makeBool(true); // already ran for this id - skip
      }
      seen->second.insert(id);
    }
    auto result = ::havel::Launcher::runSync(command);
    return Value::makeBool(result.success);
  };

  // File operations
  // `read`/`write` are the spec-mandated global core verbs (docs/specs/Havel.md
  // "Available Globals"); `*File` names are the historical spellings.
  options.host_functions["read"] = [ctx = ctx_](const auto &args) {
    return handleFileRead(args, ctx);
  };
  options.host_functions["write"] = [ctx = ctx_](const auto &args) {
    return handleFileWrite(args, ctx);
  };
  options.host_functions["readFile"] = [ctx = ctx_](const auto &args) {
    return handleFileRead(args, ctx);
  };
  options.host_functions["writeFile"] = [ctx = ctx_](const auto &args) {
    return handleFileWrite(args, ctx);
  };
  options.host_functions["fileExists"] = [ctx = ctx_](const auto &args) {
    return handleFileExists(args, ctx);
  };
  options.host_functions["fileSize"] = [ctx = ctx_](const auto &args) {
    return handleFileSize(args, ctx);
  };
  options.host_functions["deleteFile"] = [ctx = ctx_](const auto &args) {
    return handleFileDelete(args, ctx);
  };
  options.host_functions["execute"] = [ctx = ctx_](const auto &args) {
    return handleProcessExecute(args, ctx);
  };
  options.host_functions["getpid"] = [ctx = ctx_](const auto &args) {
    return handleProcessGetPid(args, ctx);
  };
  options.host_functions["getppid"] = [ctx = ctx_](const auto &args) {
    return handleProcessGetPpid(args, ctx);
  };
  options.host_functions["process.find"] = [ctx = ctx_](const auto &args) {
    return handleProcessFind(args, ctx);
  };
  options.host_functions["process.exists"] = [ctx = ctx_](const auto &args) {
    return handleProcessExists(args, ctx);
  };
  options.host_functions["process.kill"] = [ctx = ctx_](const auto &args) {
    return handleProcessKill(args, ctx);
  };
  options.host_functions["process.nice"] = [ctx = ctx_](const auto &args) {
    return handleProcessNice(args, ctx);
  };
  options.host_functions["process.run"] = [ctx = ctx_](const auto &args) {
    return handleProcessRun(args, ctx);
  };
  options.host_functions["process.runDetached"] = [ctx = ctx_](const auto &args) {
    return handleProcessRunDetached(args, ctx);
  };
  // Global aliases for convenience
  options.host_functions["run"] = [ctx = ctx_](const auto &args) {
    return handleProcessRun(args, ctx);
  };
  options.host_functions["runCapture"] = [ctx = ctx_](const auto &args) {
    return handleProcessRunCapture(args, ctx);
  };
  options.host_functions["runResult"] = [ctx = ctx_](const auto &args) {
    return handleProcessRunResult(args, ctx);
  };
  // Script-level uncaught-error hook: stores a handler the launcher invokes
  // (dispatchScriptErrorHandler) before reporting an Execution error.
  options.host_functions["on_error"] = [ctx = ctx_](const auto &args) {
    if (args.empty() || !ctx || !ctx->vm)
      return Value::makeBool(false);
    const Value &handler = args[0];
    if (!(handler.isFunctionObjId() || handler.isClosureId() ||
          handler.isHostFuncId()))
      return Value::makeBool(false);
    auto *vm = static_cast<compiler::VM *>(ctx->vm);
    vm->setGlobal("__on_error_handler", handler);
    return Value::makeBool(true);
  };
  options.host_functions["runDetached"] = [ctx = ctx_](const auto &args) {
    return handleProcessRunDetached(args, ctx);
  };
  options.host_functions["play"] = [ctx = ctx_](const auto &args) {
    return handleMediaPlay(args, ctx);
  };
}

Value SystemBridge::handleFileRead(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("readFile() requires a file path");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  auto *vm = static_cast<VM *>(ctx->vm);
  std::string path;
  if (args[0].isStringValId() || args[0].isStringId()) {
    path = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("readFile() requires a string path");
  }
  ::havel::host::FileSystemService fs;
  std::string content = fs.readFile(path);
  if (content.empty()) {
    return Value::makeNull();
  }
  auto outRef = vm->getHeap().allocateString(content);
  return Value::makeStringId(outRef.id);
}

Value SystemBridge::handleFileWrite(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.size() < 2) {
    throw std::runtime_error("writeFile() requires path and content");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  auto *vm = static_cast<VM *>(ctx->vm);
  std::string path;
  if (args[0].isStringValId() || args[0].isStringId()) {
    path = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("writeFile() requires a string path");
  }
  std::string content;
  if (args[1].isStringValId() || args[1].isStringId()) {
    content = vm->resolveStringKey(args[1]);
  } else {
    throw std::runtime_error("writeFile() requires string content");
  }
  ::havel::host::FileSystemService fs;
  return Value::makeBool(fs.writeFile(path, content));
}

Value SystemBridge::handleFileExists(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("fileExists() requires a file path");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  auto *vm = static_cast<VM *>(ctx->vm);
  std::string path;
  if (args[0].isStringValId() || args[0].isStringId()) {
    path = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("fileExists() requires a string path");
  }
  ::havel::host::FileSystemService fs;
  return Value::makeBool(fs.exists(path));
}

Value SystemBridge::handleFileSize(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("fileSize() requires a file path");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  auto *vm = static_cast<VM *>(ctx->vm);
  std::string path;
  if (args[0].isStringValId() || args[0].isStringId()) {
    path = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("fileSize() requires a string path");
  }
  ::havel::host::FileSystemService fs;
  if (!fs.exists(path)) {
    return Value::makeInt(static_cast<int64_t>(0));
  }
  return Value::makeInt(fs.getFileSize(path));
}

Value SystemBridge::handleFileDelete(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("deleteFile() requires a file path");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  auto *vm = static_cast<VM *>(ctx->vm);
  std::string path;
  if (args[0].isStringValId() || args[0].isStringId()) {
    path = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("deleteFile() requires a string path");
  }
  ::havel::host::FileSystemService fs;
  return Value::makeBool(fs.deleteFile(path));
}

Value SystemBridge::handleProcessExecute(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("execute() requires a command");
  }
  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }
  std::string command;
  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  if (args[0].isStringValId() || args[0].isStringId()) {
    command = vm->resolveStringKey(args[0]);
  } else {
    throw std::runtime_error("execute() requires a string command");
  }

  auto result = ::havel::Launcher::runSync(command);
  auto outRef = vm->getHeap().allocateString(result.out);
  return Value::makeStringId(outRef.id);
}

Value SystemBridge::handleProcessGetPid(const std::vector<Value> &args, const HostContext *ctx) {
  (void)args;
  (void)ctx;
  return Value::makeInt(static_cast<int64_t>(::havel::host::ProcessService::getCurrentPid()));
}

Value SystemBridge::handleProcessGetPpid(const std::vector<Value> &args, const HostContext *ctx) {
  (void)args;
  (void)ctx;
  return Value::makeInt(static_cast<int64_t>(::havel::host::ProcessService::getParentPid()));
}

Value SystemBridge::handleProcessFind(const std::vector<Value> &args, const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("process.find() requires a process name");
  }
  std::string name;
  if (args[0].isStringValId() || args[0].isStringId()) {
    auto *vm = static_cast<VM *>(ctx->vm);
    name = vm ? vm->resolveStringKey(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else {
    throw std::runtime_error("process.find() requires a string argument");
  }
  auto pids = ::havel::host::ProcessService::findProcesses(name);
  auto *vm = static_cast<VM *>(ctx->vm);
  if (!vm) {
    return Value::makeNull();
  }
  auto arr = vm->createHostArray();
  for (int32_t pid : pids) {
    vm->pushHostArrayValue(arr, Value::makeInt(static_cast<int64_t>(pid)));
  }
  return Value::makeArrayId(arr.id);
}

Value SystemBridge::handleProcessExists(const std::vector<Value> &args, const HostContext *ctx) {
  (void)ctx;
  if (args.empty()) {
    throw std::runtime_error("process.exists() requires a process name or PID");
  }
  if (args[0].isInt()) {
    int32_t pid = static_cast<int32_t>(args[0].asInt());
    return Value(::havel::host::ProcessService::isProcessAlive(pid));
  }
  std::string name;
  if (args[0].isStringValId() || args[0].isStringId()) {
    auto *vm = static_cast<VM *>(ctx->vm);
    name = vm ? vm->resolveStringKey(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else {
    throw std::runtime_error("process.exists() requires a string or number");
  }
  return Value(::havel::host::ProcessService::processExists(name));
}

Value SystemBridge::handleProcessKill(const std::vector<Value> &args, const HostContext *ctx) {
  (void)ctx;
  if (args.size() < 2) {
    throw std::runtime_error("process.kill() requires PID and signal");
  }
  int32_t pid = 0;
  if (args[0].isInt()) {
    pid = static_cast<int32_t>(args[0].asInt());
  } else {
    throw std::runtime_error("process.kill() requires a number PID");
  }
  // PID 0 is not "no process": kill(0, sig) signals the caller's entire
  // process group, havel included. window.pid() returns 0 when no window
  // is focused, so `process.sendSignal(window.pid(), process.SIGKILL)`
  // killed havel outright (exit status 137) the moment nothing was
  // focused. Reject it by name instead of forwarding it to kill(2).
  if (pid <= 0) {
    throw std::runtime_error(
        "process.kill(): refusing to signal PID " + std::to_string(pid) +
        " (0 and negative PIDs target process groups, including havel)");
  }
  int signal_num = -1;
  if (args[1].isInt()) {
    // Raw signum: process.SIGSTOP (19) etc. passed straight through.
    signal_num = static_cast<int>(args[1].asInt());
  } else if (args[1].isStringValId() || args[1].isStringId()) {
    auto *vm = static_cast<VM *>(ctx->vm);
    std::string sig = vm ? vm->resolveStringKey(args[1]) : strVal(args[1], ctx ? ctx->vm : nullptr);
    auto mapped = ::havel::host::ProcessService::signalFromName(sig);
    if (!mapped) {
      // Previously unknown names silently fell through to SIGTERM, so
      // process.kill(pid, "SIGSTOP") terminated the target instead of
      // pausing it. Unknown signal names must be loud.
      throw std::runtime_error("process.kill(): unknown signal '" + sig + "'");
    }
    signal_num = *mapped;
  } else {
    throw std::runtime_error("process.kill() requires a string or number signal");
  }
  return Value::makeBool(::havel::host::ProcessService::sendSignal(pid, signal_num));
}

Value SystemBridge::handleProcessNice(const std::vector<Value> &args, const HostContext *ctx) {
  (void)ctx;
  if (args.size() < 2) {
    throw std::runtime_error("process.nice() requires PID and nice value");
  }
  int32_t pid = 0;
  if (args[0].isInt()) {
    pid = static_cast<int32_t>(args[0].asInt());
  } else {
    throw std::runtime_error("process.nice() requires a number PID");
  }
  int64_t nice = 0;
  if (args[1].isInt()) {
    nice = args[1].asInt();
  } else {
    throw std::runtime_error("process.nice() requires a number nice value");
  }
  // Nice range: -20 (highest priority) to 19 (lowest)
  if (nice < -20 || nice > 19) {
    throw std::runtime_error("process.nice() nice value must be between -20 and 19");
  }
  return Value::makeBool(::havel::host::ProcessService::setNice(pid, static_cast<int>(nice)));
}

Value SystemBridge::handleProcessRun(const std::vector<Value> &args, const HostContext *ctx) {
  (void)ctx;
  if (args.empty()) {
    throw std::runtime_error("process.run() requires a command");
  }
  std::string cmd;
  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  // A string is a shell command line ("cmd arg | other"), an array is an
  // argv vector that is exec'd directly: no word splitting and no globbing,
  // so an argument containing spaces stays one argument. Same contract as
  // process.pipe and as the __proc.run host function.
  bool useShell = true;
  std::string executable;
  std::vector<std::string> execArgs;
  if (args[0].isStringValId() || args[0].isStringId()) {
    cmd = vm ? vm->resolveStringKey(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else if (args[0].isArrayId()) {
    auto arr = ArrayRef{args[0].asArrayId()};
    size_t len = vm->getHostArrayLength(arr);
    if (len == 0) {
      throw std::runtime_error("process.run() requires a non-empty array");
    }
    useShell = false;
    executable = vm->resolveStringKey(vm->getHostArrayValue(arr, 0));
    for (size_t i = 1; i < len; ++i) {
      execArgs.push_back(vm->resolveStringKey(vm->getHostArrayValue(arr, i)));
    }
  } else {
    throw std::runtime_error("process.run() requires a string or array command");
  }
  // Subprocess spawn+wait: runs on a worker under the A+C model; the
  // result object is built VM-side on resume.
  auto *vm_ = vm;
  compiler::VMApi api(*vm);
  return api.runBlocking(
      [cmd, useShell, executable, execArgs]() -> compiler::AsyncCxxResult {
        ::havel::ProcessResult result;
        if (useShell) {
          result = ::havel::Launcher::runSync(cmd);
        } else {
          ::havel::LaunchParams params;
          params.method = ::havel::Method::Sync;
          result = ::havel::Launcher::run(executable, execArgs, params);
        }
        return std::static_pointer_cast<void>(
            std::make_shared<::havel::ProcessResult>(std::move(result)));
      },
      [vm_](const compiler::AsyncCxxResult &cell) -> Value {
        auto result = std::static_pointer_cast<::havel::ProcessResult>(cell);
        auto obj = vm_->createHostObject();
        auto guard = vm_->makeRoot(Value::makeObjectId(obj.id));
        vm_->setHostObjectField(obj, "pid", Value::makeInt(result->pid));
        vm_->setHostObjectField(obj, "exitCode", Value::makeInt(result->exitCode));
        // success follows the EXIT STATUS, not the spawn: a command that ran
        // and exited non-zero is not a success (modules/std/process.hv's ok(),
        // capture() and runOrThrow() all depend on it).
        const bool ok = result->error.empty() && result->exitCode == 0;
        vm_->setHostObjectField(obj, "success", Value::makeBool(ok));
        if (result->error.empty()) {
          vm_->setHostObjectField(obj, "error", Value::makeNull());
        } else {
          auto errRef = vm_->getHeap().allocateString(result->error);
          vm_->setHostObjectField(obj, "error", Value::makeStringId(errRef.id));
        }
        auto outRef = vm_->getHeap().allocateString(result->out);
        vm_->setHostObjectField(obj, "stdout", Value::makeStringId(outRef.id));
        auto errOutRef = vm_->getHeap().allocateString(result->err);
        vm_->setHostObjectField(obj, "stderr", Value::makeStringId(errOutRef.id));
        return Value::makeObjectId(obj.id);
      });
}

Value SystemBridge::handleProcessRunCapture(const std::vector<Value> &args,
                                            const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("runCapture() requires a command");
  }
  std::string cmd;
  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  if (args[0].isStringValId() || args[0].isStringId()) {
    cmd = vm ? vm->toString(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else if (args[0].isArrayId()) {
    auto arr = ArrayRef{args[0].asArrayId()};
    size_t len = vm->getHostArrayLength(arr);
    if (len == 0) {
      throw std::runtime_error("runCapture() requires a non-empty array");
    }
    cmd = vm->resolveStringKey(vm->getHostArrayValue(arr, 0));
    for (size_t i = 1; i < len; ++i) {
      cmd += " " + vm->resolveStringKey(vm->getHostArrayValue(arr, i));
    }
  } else {
    throw std::runtime_error("runCapture() requires a string or array command");
  }
  // Subprocess spawn+wait+capture: worker-side under the A+C model.
  auto *vm_ = vm;
  compiler::VMApi api(*vm);
  return api.runBlocking(
      [cmd]() -> compiler::AsyncCxxResult {
        auto result = ::havel::Launcher::runSync(cmd);
        return std::static_pointer_cast<void>(std::make_shared<std::string>(std::move(result.out)));
      },
      [vm_](const compiler::AsyncCxxResult &cell) -> Value {
        auto out = std::static_pointer_cast<std::string>(cell);
        auto strRef = vm_->getHeap().allocateString(*out);
        return Value::makeStringId(strRef.id);
      });
}

// Bash-shaped command result: success/exitCode/stdout/stderr (+ the
// __proc_result marker string coercion and pipeline stages key on).
// Optional second argument is stdin: raw text, or a previous result object
// (its stdout is forwarded). Backtick captures and every pipeline stage
// after the first compile to this.
Value SystemBridge::handleProcessRunResult(const std::vector<Value> &args,
                                           const HostContext *ctx) {
  if (args.empty()) {
    throw std::runtime_error("runResult() requires a command");
  }
  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  std::string cmd;
  if (args[0].isStringValId() || args[0].isStringId()) {
    cmd = vm ? vm->toString(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else if (args[0].isArrayId()) {
    auto arr = ArrayRef{args[0].asArrayId()};
    size_t len = vm->getHostArrayLength(arr);
    if (len == 0) {
      throw std::runtime_error("runResult() requires a non-empty array");
    }
    cmd = vm->resolveStringKey(vm->getHostArrayValue(arr, 0));
    for (size_t i = 1; i < len; ++i) {
      cmd += " " + vm->resolveStringKey(vm->getHostArrayValue(arr, i));
    }
  } else {
    throw std::runtime_error("runResult() requires a string or array command");
  }

  // Optional stdin: raw string, or a prior result object (take .stdout).
  std::string stdinText;
  if (args.size() > 1 && !args[1].isNull() && vm) {
    const Value &src = args[1];
    if (src.isObjectId()) {
      compiler::VMApi api(*vm);
      Value prev = api.getField(src, "stdout");
      if (prev.isStringId() || prev.isStringValId()) {
        stdinText = vm->toString(prev);
      }
    } else if (src.isStringId() || src.isStringValId()) {
      stdinText = vm->toString(src);
    }
  }

  auto *vm_ = vm;
  compiler::VMApi api(*vm);
  return api.runBlocking(
      [cmd, stdinText]() -> compiler::AsyncCxxResult {
        ::havel::LaunchParams params;
        params.method = ::havel::Method::Shell;
        params.input = stdinText;
        auto result = ::havel::Launcher::run(cmd, params);
        return std::static_pointer_cast<void>(
            std::make_shared<::havel::ProcessResult>(std::move(result)));
      },
      [vm_](const compiler::AsyncCxxResult &cell) -> Value {
        auto result = std::static_pointer_cast<::havel::ProcessResult>(cell);
        auto obj = vm_->createHostObject();
        auto guard = vm_->makeRoot(Value::makeObjectId(obj.id));
        const bool ok = result->error.empty() && result->exitCode == 0;
        vm_->setHostObjectField(obj, "__proc_result", Value::makeBool(true));
        vm_->setHostObjectField(obj, "success", Value::makeBool(ok));
        vm_->setHostObjectField(obj, "exitCode",
                                Value::makeInt(result->exitCode));
        vm_->setHostObjectField(obj, "pid", Value::makeInt(result->pid));
        auto outRef = vm_->getHeap().allocateString(result->out);
        vm_->setHostObjectField(obj, "stdout", Value::makeStringId(outRef.id));
        auto errOutRef = vm_->getHeap().allocateString(result->err);
        vm_->setHostObjectField(obj, "stderr", Value::makeStringId(errOutRef.id));
        if (result->error.empty()) {
          vm_->setHostObjectField(obj, "error", Value::makeNull());
        } else {
          auto errRef = vm_->getHeap().allocateString(result->error);
          vm_->setHostObjectField(obj, "error", Value::makeStringId(errRef.id));
        }
        return Value::makeObjectId(obj.id);
      });
}

Value SystemBridge::handleProcessRunDetached(const std::vector<Value> &args,
                                             const HostContext *ctx) {
  (void)ctx;
  if (args.empty()) {
    throw std::runtime_error("process.runDetached() requires a command");
  }
  std::string cmd;
  bool useShell = true;
  std::string executable;
  std::vector<std::string> execArgs;
  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  if (args[0].isStringValId() || args[0].isStringId()) {
    cmd = vm ? vm->resolveStringKey(args[0]) : strVal(args[0], ctx ? ctx->vm : nullptr);
  } else if (args[0].isArrayId()) {
    auto arr = ArrayRef{args[0].asArrayId()};
    size_t len = vm->getHostArrayLength(arr);
    if (len == 0) {
      throw std::runtime_error("process.runDetached() requires a non-empty array");
    }
    // A string is a shell command line, an array is an argv vector that is
    // exec'd directly (same contract as process.run).
    useShell = false;
    executable = vm->resolveStringKey(vm->getHostArrayValue(arr, 0));
    for (size_t i = 1; i < len; ++i) {
      execArgs.push_back(vm->resolveStringKey(vm->getHostArrayValue(arr, i)));
    }
  } else {
    throw std::runtime_error("process.runDetached() requires a string or array command");
  }
  auto result = useShell ? ::havel::Launcher::runDetached(cmd)
                          : ::havel::Launcher::runDetached(executable, execArgs);
  return Value::makeInt(result.pid);
}

// Alias implementations - forward to appropriate bridge handlers
Value SystemBridge::handleMediaPlay(const std::vector<Value> &args, const HostContext *ctx) {
  return MediaBridge::handleMediaPlay(args, ctx);
}

// ============================================================================
// System Detection Implementation
// ============================================================================

Value SystemBridge::handleSystemDetect(const std::vector<Value> &args, const HostContext *ctx) {
  (void)args;
  if (debugging::debug_io)
    ::havel::warn("[SystemDetect] ctx={} ctx->vm={}", static_cast<const void *>(ctx),
                  ctx ? static_cast<const void *>(ctx->vm) : nullptr);

  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }

  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  auto obj = vm->createHostObject();
  auto guard = vm->makeRoot(Value::makeObjectId(obj.id));

  auto sysInfo = ::havel::HardwareDetector::detectSystem();
  if (debugging::debug_io)
    ::havel::warn("[SystemDetect] detected OS={}", sysInfo.os);

  // Allocate strings on heap for non-empty values
  auto makeStr = [vm](const std::string &s) -> Value {
    if (s.empty())
      return Value::makeNull();
    auto ref = vm->getHeap().allocateString(s);
    return Value::makeStringId(ref.id);
  };

  vm->setHostObjectField(obj, "os", makeStr(sysInfo.os));
  if (debugging::debug_io)
    ::havel::warn("[SystemDetect] set os field");
  vm->setHostObjectField(obj, "shell", makeStr(sysInfo.shell));
  vm->setHostObjectField(obj, "user", makeStr(sysInfo.user));
  vm->setHostObjectField(obj, "home", makeStr(sysInfo.home));
  vm->setHostObjectField(obj, "hostname", makeStr(sysInfo.hostname));
  if (debugging::debug_io)
    ::havel::warn("[SystemDetect] all fields set, returning");

  // Linux-specific fields (always set, even if empty)
  vm->setHostObjectField(obj, "displayProtocol", makeStr(sysInfo.displayProtocol));
  vm->setHostObjectField(obj, "display", makeStr(sysInfo.display));
  const std::string window_manager =
      sysInfo.windowManager.empty() ? "unknown" : sysInfo.windowManager;
  vm->setHostObjectField(obj, "windowManager", makeStr(window_manager));
  vm->setHostObjectField(obj, "desktopEnv", makeStr(sysInfo.desktopEnv));

  return Value::makeObjectId(obj.id);
}

Value SystemBridge::handleSystemHardware(const std::vector<Value> &args, const HostContext *ctx) {
  (void)args;

  if (!ctx || !ctx->vm) {
    return Value::makeNull();
  }

  auto *vm = static_cast<compiler::VM *>(ctx->vm);
  auto obj = vm->createHostObject();
  auto guard = vm->makeRoot(Value::makeObjectId(obj.id));

  // Use HardwareDetector for hardware detection
  auto hwInfo = ::havel::HardwareDetector::detectHardware();

  // Helper to create string or null
  auto makeStr = [vm](const std::string &s) -> Value {
    if (s.empty())
      return Value::makeNull();
    auto ref = vm->getHeap().allocateString(s);
    return Value::makeStringId(ref.id);
  };

  vm->setHostObjectField(obj, "cpu", makeStr(hwInfo.cpu));
  vm->setHostObjectField(obj, "cpuCores", Value::makeInt(static_cast<int64_t>(hwInfo.cpuCores)));
  vm->setHostObjectField(obj, "cpuThreads",
                         Value::makeInt(static_cast<int64_t>(hwInfo.cpuThreads)));
  vm->setHostObjectField(obj, "cpuFrequency", Value::makeDouble(hwInfo.cpuFrequency));
  vm->setHostObjectField(obj, "cpuUsage", Value::makeDouble(hwInfo.cpuUsage));
  vm->setHostObjectField(obj, "gpu", makeStr(hwInfo.gpu));
  vm->setHostObjectField(obj, "gpuTemperature", Value::makeDouble(hwInfo.gpuTemperature));

  // Memory info (all in bytes)
  vm->setHostObjectField(obj, "ramTotal", Value::makeInt(static_cast<int64_t>(hwInfo.ramTotal)));
  vm->setHostObjectField(obj, "ramUsed", Value::makeInt(static_cast<int64_t>(hwInfo.ramUsed)));
  vm->setHostObjectField(obj, "ramFree", Value::makeInt(static_cast<int64_t>(hwInfo.ramFree)));

  // Swap info (in bytes)
  vm->setHostObjectField(obj, "swapTotal", Value::makeInt(static_cast<int64_t>(hwInfo.swapTotal)));
  vm->setHostObjectField(obj, "swapUsed", Value::makeInt(static_cast<int64_t>(hwInfo.swapUsed)));
  vm->setHostObjectField(obj, "swapFree", Value::makeInt(static_cast<int64_t>(hwInfo.swapFree)));

  vm->setHostObjectField(obj, "motherboard", makeStr(hwInfo.motherboard));
  vm->setHostObjectField(obj, "bios", makeStr(hwInfo.bios));
  vm->setHostObjectField(obj, "cpuTemperature", Value::makeDouble(hwInfo.cpuTemperature));

  // Storage array
  auto storageArr = vm->createHostArray();
  auto storageArrGuard = vm->makeRoot(Value::makeArrayId(storageArr.id));
  for (const auto &device : hwInfo.storage) {
    auto storageObj = vm->createHostObject();
    auto storageObjGuard = vm->makeRoot(Value::makeObjectId(storageObj.id));
    vm->setHostObjectField(storageObj, "name", makeStr(device.name));
    vm->setHostObjectField(storageObj, "model", makeStr(device.model));
    vm->setHostObjectField(storageObj, "size", Value::makeInt(static_cast<int64_t>(device.size)));
    vm->setHostObjectField(storageObj, "used", Value::makeInt(static_cast<int64_t>(device.used)));
    vm->setHostObjectField(storageObj, "free", Value::makeInt(static_cast<int64_t>(device.free)));
    vm->setHostObjectField(storageObj, "type", makeStr(device.type));
    vm->setHostObjectField(storageObj, "mountPoint", makeStr(device.mountPoint));
    vm->setHostObjectField(storageObj, "filesystem", makeStr(device.filesystem));
    vm->pushHostArrayValue(storageArr, Value::makeObjectId(storageObj.id));
  }
  vm->setHostObjectField(obj, "storage", Value::makeArrayId(storageArr.id));

  return Value::makeObjectId(obj.id);
}

} // namespace havel::compiler
