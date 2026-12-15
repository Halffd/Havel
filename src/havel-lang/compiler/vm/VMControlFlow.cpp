#include "VM.hpp"
#include "VMInternals.hpp"
#include <unistd.h>
#include "../../../utils/Logger.hpp"
#include "../../utils/ErrorPrinter.hpp"
#include "../runtime/RuntimeSupport.hpp"
#include "../../runtime/concurrency/DependencyTracker.hpp"
#include "../../runtime/concurrency/WatcherRegistry.hpp"
#include "../../runtime/concurrency/Fiber.hpp"
#include "../prototypes/PrototypeRegistry.hpp"
#include "core/config/ConfigManager.hpp"
#include <cmath>
#include <iostream>
#include <set>
#include <sstream>
#include <algorithm>
#include <numeric>
#include <regex>

// External FFI/JIT helper functions
extern "C" uint64_t havel_vm_ffi_call(void *vm_ptr, uint64_t fn_ptr_raw, uint64_t ret_type_raw,
                                      uint64_t param_types_raw, uint64_t args_array_raw,
                                      uint32_t arg_count);

namespace havel::compiler {

bool VM::execControlFlowOp(const Instruction &instruction) {
  switch (instruction.opcode) {
  case OpCode::CALL_DYN: {
    uint32_t arg_count = popStack().asInt();
    if (stack.size() < static_cast<size_t>(arg_count) + 1) {
      COMPILER_THROW("Stack underflow during CALL_DYN");
    }
    {
      std::vector<Value> args = takeCallArgScratch();
      args.resize(arg_count);
      for (uint32_t i = 0; i < arg_count; ++i) {
        args[arg_count - 1 - i] = popStack();
      }
      Value callee_value = popStack();
      doCall(callee_value, std::move(args));
    }
    break;
  }
  case OpCode::CALL_SPREAD: {
    if (instruction.operands.size() < 2 || !instruction.operands[0].isInt() ||
        !instruction.operands[1].isInt()) {
      COMPILER_THROW("CALL_SPREAD expects operands: <uint32 lit_before, uint32 lit_after>");
    }
    uint32_t lit_before = instruction.operands[0].asInt();
    uint32_t lit_after = instruction.operands[1].asInt();
    if (stack.size() < lit_before + lit_after + 2) {
      COMPILER_THROW("Stack underflow during CALL_SPREAD");
    }
    {
      // Pop lit_after values (in reverse)
      std::vector<Value> after_args(lit_after);
      for (uint32_t i = 0; i < lit_after; ++i) {
        after_args[lit_after - 1 - i] = popStack();
      }
      // Pop and expand the spread array
      Value array_val = popStack();
      std::vector<Value> spread_elements;
      if (array_val.isArrayId()) {
        auto *arr = heap_.array(array_val.asArrayId());
        if (arr) {
          spread_elements.reserve(arr->size());
          for (auto &elem : *arr) {
            spread_elements.push_back(elem);
          }
        }
      }
      // Pop lit_before values (in reverse)
      std::vector<Value> before_args(lit_before);
      for (uint32_t i = 0; i < lit_before; ++i) {
        before_args[lit_before - 1 - i] = popStack();
      }
      Value callee_value = popStack();
      // Combine: before_args + spread_elements + after_args
      std::vector<Value> all_args;
      all_args.reserve(lit_before + spread_elements.size() + lit_after);
      for (auto &a : before_args)
        all_args.push_back(a);
      for (auto &a : spread_elements)
        all_args.push_back(a);
      for (auto &a : after_args)
        all_args.push_back(a);
      doCall(callee_value, std::move(all_args));
    }
    break;
  }
  case OpCode::CALL: {
    uint32_t arg_count = instruction.operands[0].asInt();
    if (stack.size() < static_cast<size_t>(arg_count) + 1) {
      COMPILER_THROW("Stack underflow during CALL");
    }

    std::vector<Value> args = takeCallArgScratch();
    args.resize(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args[arg_count - 1 - i] = popStack();
    }
    Value callee_value = popStack();

    // Handle callable objects (Lua-style __call metamethod, or op_call operator)
    if (callee_value.isObjectId()) {
      auto *obj = heap_.object(callee_value.asObjectId());
      if (obj) {
        // Look up __call or op_call in the object and its prototype chain
        GCHeap::ObjectEntry *search = obj;
        Value callFn = Value::makeNull();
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
          // Module wrapper functions (registered by deepWrapModuleFunctions
          // under $module_fn_/$module_closure_ names) take no self: Havel
          // modules have no implicit receiver (AGENTS: only classes with @
          // have receiver semantics). Prepending the namespace object would
          // leak it into variadic exports like print's fn print(...args).
          bool isModuleWrapper = false;
          if (callFn.isHostFuncId() && callFn.asHostFuncId() < host_function_names_.size()) {
            const std::string &wname = host_function_names_[callFn.asHostFuncId()];
            isModuleWrapper =
                wname.rfind("$module_fn_", 0) == 0 || wname.rfind("$module_closure_", 0) == 0;
          }
          std::vector<Value> callArgs;
          if (!isModuleWrapper) {
            // Call __call with self as first arg
            callArgs.push_back(callee_value);
          }
          callArgs.insert(callArgs.end(), args.begin(), args.end());
          doCall(callFn, std::move(callArgs));
          break;
        }
      }
    }

    // Handle bound methods (lightweight BoundMethod struct)
    if (callee_value.isBoundMethodId()) {
      auto *bm = heap_.boundMethod(callee_value.asBoundMethodId());
      if (bm && (bm->fn.isHostFuncId() || bm->fn.isFunctionObjId() || bm->fn.isClosureId())) {
        std::vector<Value> boundArgs;
        boundArgs.push_back(bm->self);
        boundArgs.insert(boundArgs.end(), args.begin(), args.end());
        doCall(bm->fn, std::move(boundArgs));
        break;
      }
    }

    // Handle bound method objects (from runtime member lookup)
    if (callee_value.isObjectId()) {
      auto *obj = heap_.object(callee_value.asObjectId());
      if (obj) {
        auto fnIt = obj->find("fn");
        auto selfIt = obj->find("self");
        if (fnIt != obj->end() && selfIt != obj->end() &&
            (fnIt->second.isHostFuncId() || fnIt->second.isFunctionObjId() ||
             fnIt->second.isClosureId())) {
          // Prepend self to args
          std::vector<Value> boundArgs;
          boundArgs.push_back(selfIt->second);
          boundArgs.insert(boundArgs.end(), args.begin(), args.end());
          doCall(fnIt->second, std::move(boundArgs));
          break;
        }
      }
    }

    // Validate that callee is callable before attempting to call
    if (!callee_value.isHostFuncId() && !callee_value.isFunctionObjId() &&
        !callee_value.isClosureId() && !callee_value.isCoroutineId() &&
        !callee_value.isBoundMethodId()) {
      // Check if it's an object with __call or op_call
      bool isCallableObject = false;
      if (callee_value.isObjectId()) {
        auto *obj = heap_.object(callee_value.asObjectId());
        if (obj) {
          auto *callVal = obj->get("__call");
          if (!callVal)
            callVal = obj->get("op_call");
          if (callVal &&
              (callVal->isHostFuncId() || callVal->isFunctionObjId() || callVal->isClosureId())) {
            isCallableObject = true;
          }
        }
      }
      if (!isCallableObject) {
        std::string calleeType = callee_value.isNull()       ? "null"
                                 : callee_value.isInt()      ? "int"
                                 : callee_value.isStringId() ? "string"
                                 : callee_value.isObjectId() ? "object"
                                 : callee_value.isBool()     ? "bool"
                                 : callee_value.isArrayId()  ? "array"
                                 : callee_value.isSetId()    ? "set"
                                                             : "unknown";

        // Build Python-style traceback by walking the call stack
        std::string traceback = "\nTraceback (most recent call last):";
        for (size_t i = 0; i < frame_count_; ++i) {
          auto &frame = frame_arena_[i];
          if (frame.function) {
            auto loc = nearestSourceLocation(*frame.function, frame.ip);
            if (loc.line > 0) {
              traceback += "\n  File \"<bytecode>\", line " + std::to_string(loc.line) + ":" +
                           std::to_string(loc.column);
            } else {
              traceback += "\n  File \"<bytecode>\", line <unknown>";
            }
            if (!frame.function->name.empty()) {
              traceback += ", in " + frame.function->name;
            }
          }
        }
        traceback +=
            "\n    " + std::string("Attempted to call non-callable value of type ") + calleeType;

        COMPILER_THROW("TypeError: Attempted to call non-callable value of type " + calleeType +
                       traceback);
      }
    }

    doCall(callee_value, std::move(args));
    break;
  }

  case OpCode::FFI_CALL: {
    // FFI_CALL operands: [ret_type_raw, param_types_raw, arg_count]
    if (instruction.operands.size() != 3 || !instruction.operands[0].isInt() ||
        !instruction.operands[1].isInt() || !instruction.operands[2].isInt()) {
      COMPILER_THROW("FFI_CALL expects operands: <ret_type_raw, param_types_raw, arg_count>");
    }

    uint64_t ret_type_raw = instruction.operands[0].asInt();
    uint64_t param_types_raw = instruction.operands[1].asInt();
    uint32_t arg_count = instruction.operands[2].asInt();

    if (stack.size() < arg_count + 4) {
      COMPILER_THROW("Stack underflow during FFI_CALL");
    }

    // Pop arg_count arguments
    std::vector<Value> args = takeCallArgScratch();
    args.resize(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args[arg_count - 1 - i] = popStack();
    }

    // Pop fn_ptr
    Value fn_ptr_val = popStack();
    if (!fn_ptr_val.isPtr()) {
      COMPILER_THROW("FFI_CALL: fn_ptr must be a pointer");
    }
    void *fn_ptr = fn_ptr_val.asPtr();

    // Call VM helper for direct libffi call
    Value result =
        Value::fromRawBits(havel_vm_ffi_call(this, reinterpret_cast<uint64_t>(fn_ptr),
                                             instruction.operands[0].asInt(), // ret_type_raw
                                             instruction.operands[1].asInt(), // param_types_raw
                                             0, // args_array_raw (not used in this path)
                                             arg_count));

    pushStack(result);
    break;
  }

  case OpCode::TAIL_CALL: {
    // TAIL_CALL not fully implemented, fall back to regular CALL
    uint32_t arg_count = instruction.operands[0].asInt();
    if (stack.size() < static_cast<size_t>(arg_count) + 1) {
      COMPILER_THROW("Stack underflow during TAIL_CALL");
    }

    std::vector<Value> args = takeCallArgScratch();
    args.resize(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args[arg_count - 1 - i] = popStack();
    }
    Value callee_value = popStack();
    // Validate that callee is callable before attempting to call
    if (!callee_value.isHostFuncId() && !callee_value.isFunctionObjId() &&
        !callee_value.isClosureId() && !callee_value.isCoroutineId() &&
        !callee_value.isBoundMethodId()) {
      bool isCallableObject = false;
      if (callee_value.isObjectId()) {
        auto *obj = heap_.object(callee_value.asObjectId());
        if (obj) {
          auto *callVal = obj->get("__call");
          if (!callVal)
            callVal = obj->get("op_call");
          if (callVal &&
              (callVal->isHostFuncId() || callVal->isFunctionObjId() || callVal->isClosureId())) {
            isCallableObject = true;
          }
        }
      }
      if (!isCallableObject) {
        std::string calleeType = callee_value.isNull()       ? "null"
                                 : callee_value.isInt()      ? "int"
                                 : callee_value.isStringId() ? "string"
                                 : callee_value.isObjectId() ? "object"
                                 : callee_value.isBool()     ? "bool"
                                 : callee_value.isArrayId()  ? "array"
                                 : callee_value.isSetId()    ? "set"
                                                             : "unknown";

        // Build Python-style traceback by walking the call stack
        std::string traceback = "\nTraceback (most recent call last):";
        for (size_t i = 0; i < frame_count_; ++i) {
          auto &frame = frame_arena_[i];
          if (frame.function) {
            auto loc = nearestSourceLocation(*frame.function, frame.ip);
            if (loc.line > 0) {
              traceback += "\n  File \"<bytecode>\", line " + std::to_string(loc.line) + ":" +
                           std::to_string(loc.column);
            } else {
              traceback += "\n  File \"<bytecode>\", line <unknown>";
            }
            if (!frame.function->name.empty()) {
              traceback += ", in " + frame.function->name;
            }
          }
        }
        traceback +=
            "\n    " + std::string("Attempted to call non-callable value of type ") + calleeType;

        COMPILER_THROW("TypeError: Attempted to call non-callable value of type " + calleeType +
                       traceback);
      }
    }

    doTailCall(callee_value, std::move(args));
    break;
  }

  case OpCode::CALL_IF_FUNCTION: {
    // Auto-call: if top of stack is callable, call it with 0 args.
    // Otherwise, leave the value on stack (no-op).
    // Used for: bare identifier as statement (newline) or pipe left operand (title |> print).
    if (stack.empty()) {
      COMPILER_THROW("CALL_IF_FUNCTION: stack underflow");
    }
    Value callee_value = stack.back();
    if (callee_value.isHostFuncId() || callee_value.isFunctionObjId() ||
        callee_value.isClosureId() || callee_value.isBoundMethodId()) {
      stack.pop_back();
      doCall(callee_value, {});
    }
    // Not callable: leave value on stack (no-op)
    break;
  }

  case OpCode::CALL_METHOD: {
    // Dispatches based on receiver type without boxing.
    // Operands: <string method_name, uint32 arg_count[, bool is_pipe_stage]>.
    // is_pipe_stage is set by pipeline compilation (`data |> doubled`) and
    // gates the script-global fallback below - only pipe stages may call a
    // same-named global with the receiver as the first argument.
    if (instruction.operands.size() < 2 || instruction.operands.size() > 3 ||
        !instruction.operands[0].isStringValId() || !instruction.operands[1].isInt()) {
      COMPILER_THROW("CALL_METHOD expects operands: <string method_name, uint32 arg_count[, bool "
                     "is_pipe_stage]>");
    }
    const bool isPipeCall = instruction.operands.size() >= 3 && instruction.operands[2].isBool() &&
                            instruction.operands[2].asBool();

    uint32_t strIndex = instruction.operands[0].asStringValId();
    const auto &cf_cm = currentFrame();
    const BytecodeChunk *resolveChunkCM = cf_cm.chunk ? cf_cm.chunk : current_chunk;
    std::string method_name;
    if (resolveChunkCM) {
      method_name = resolveChunkCM->getString(strIndex);
    }
    method_name = operatorSymbolToMethodName(method_name);
    uint32_t arg_count = instruction.operands[1].asInt();

    // Receiver is at stack top - arg_count positions down
    if (stack.size() < static_cast<size_t>(arg_count) + 1) {
      COMPILER_THROW("Stack underflow during CALL_METHOD (stack=" + std::to_string(stack.size()) +
                     " need=" + std::to_string(arg_count + 1) + " method=" + method_name + ")");
    }

    // Peek at receiver (don't pop yet)
    std::vector<Value> temp_args;
    temp_args.reserve(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      temp_args.push_back(stack.back());
      stack.pop_back();
    }
    Value receiver = stack.back();
    // Push args back in reverse order
    for (auto it = temp_args.rbegin(); it != temp_args.rend(); ++it) {
      pushStack(*it);
    }

    // Determine type name for dispatch
    std::string type_name;
    uint32_t host_func_idx = 0;
    bool found_host = false;
    bool found_via_module = false;
    bool isInstanceFunc = false;
    bool isClassNewCall = false;
    Value classProtoForNew = Value::makeNull();
    Value vm_func = Value::makeNull();
    if (receiver.isStringValId() || receiver.isStringId() || receiver.isRegexValId()) {
      type_name = "string";
    } else if (receiver.isInt()) {
      type_name = "int";
    } else if (receiver.isDouble()) {
      type_name = "float";
    } else if (receiver.isBool()) {
      type_name = "bool";
    } else if (receiver.isArrayId()) {
      type_name = "array";
    } else if (receiver.isObjectId()) {
      type_name = "object";
    } else if (receiver.isSetId()) {
      type_name = "set";
    } else if (receiver.isThreadId()) {
      type_name = "thread";
    } else if (receiver.isIntervalId()) {
      type_name = "interval";
    } else if (receiver.isTimeoutId()) {
      type_name = "timeout";
    } else if (receiver.isWaitGroupId()) {
      type_name = "waitgroup";
    } else if (receiver.isChannelId()) {
      type_name = "channel";
    } else if (receiver.isRangeId()) {
      type_name = "range";
    } else if (receiver.isHostFuncId()) {
      // Property call first: hostfunc.prop(args) - properties attached
      // via OBJECT_SET (fn.prop = ...) live in hostfunc_properties_.
      // Module-exported closures are wrapped as host functions and carry
      // their closure properties over (deepWrapModuleFunctions), e.g.
      // debounce's wrapped.cancel. Without this lookup those calls fell
      // through to the dotted-name resolution and silently returned null.
      {
        uint32_t recvIdx = receiver.asHostFuncId();
        auto propIt = hostfunc_properties_.find(recvIdx);
        if (propIt != hostfunc_properties_.end()) {
          auto *props = heap_.object(propIt->second.id);
          if (props) {
            auto it = props->find(method_name);
            if (it != props->end()) {
              if (it->second.isHostFuncId()) {
                host_func_idx = it->second.asHostFuncId();
                found_host = true;
                found_via_module = true; // prop call: no implicit receiver arg
              } else if (it->second.isFunctionObjId() || it->second.isClosureId()) {
                vm_func = it->second;
                isInstanceFunc = false;
                found_via_module = true;
              }
            }
          }
        }
      }
      if (!found_host) {
        // Dotted host function call: e.g. interval.start(100, fn)
        // Resolve "interval.start" by concatenating receiver name + "." + method_name
        std::string receiver_name;
        if (receiver.asHostFuncId() < host_function_names_.size()) {
          receiver_name = host_function_names_[receiver.asHostFuncId()];
        }
        std::string dotted_name = receiver_name + "." + method_name;
        for (size_t i = 0; i < host_function_names_.size(); ++i) {
          if (host_function_names_[i] == dotted_name) {
            host_func_idx = static_cast<uint32_t>(i);
            found_host = true;
            found_via_module = true; // Don't pass receiver as self
            break;
          }
        }
      }
      if (!found_host && vm_func.isNull()) {
        for (uint32_t i = 0; i < arg_count; ++i)
          popStack();
        popStack();
        pushStack(Value::makeNull());
        break;
      }
    } else if (receiver.isClosureId()) {
      // Closure field call: `closure.prop(args)` - properties live in
      // closure_properties_ (OBJECT_SET stores them there for closures).
      // Without this arm the generic else below silently pushed null, so
      // `wrapped.cancel()` on debounce's returned closure never ran the
      // cancel fn and the debouncer kept firing.
      auto propIt = closure_properties_.find(receiver.asClosureId());
      if (propIt != closure_properties_.end()) {
        auto *props = heap_.object(propIt->second.id);
        if (props) {
          auto it = props->find(method_name);
          if (it != props->end()) {
            if (it->second.isHostFuncId()) {
              host_func_idx = it->second.asHostFuncId();
              found_host = true;
              found_via_module = true; // closure props: don't pass receiver as self
            } else if (it->second.isFunctionObjId() || it->second.isClosureId()) {
              vm_func = it->second;
              isInstanceFunc = false; // closure props get no implicit self
              found_via_module = true;
            }
          }
        }
      }
      if (!found_host && vm_func.isNull()) {
        // No such property: return null like other receivers
        for (uint32_t i = 0; i < arg_count; ++i)
          popStack();
        popStack(); // receiver
        pushStack(Value::makeNull());
        break;
      }
    } else {
      for (uint32_t i = 0; i < arg_count; ++i)
        popStack();
      popStack(); // receiver
      pushStack(Value::makeNull());
      break;
    }

    // Look up method: 0. Object instance field, 1. Host prototype, 2. Module monkey-patch, 3. Class
    // prototype chain

    // 0. If receiver is an object, check for direct callable field FIRST.
    // Namespace objects like `process` have host function fields (e.g. `find`)
    // that must take priority over prototype methods (e.g. `object.find`).
    if (receiver.isObjectId()) {
      auto *instanceObj = heap_.object(receiver.asObjectId());
      // Lazy module proxy: trigger module initialization before field lookup
      if (instanceObj) {
        auto *lazyFlag = instanceObj->get("__lazy__");
        if (lazyFlag && lazyFlag->isBool() && lazyFlag->asBool()) {
          auto *modNameVal = instanceObj->get("__module__");
          std::string modName;
          if (modNameVal) {
            if (modNameVal->isStringId()) {
              if (auto *s = heap_.string(modNameVal->asStringId()))
                modName = *s;
            } else if (modNameVal->isStringValId() && current_chunk) {
              modName = current_chunk->getString(modNameVal->asStringValId());
            }
          }
          if (!modName.empty()) {
            ensureModuleLoaded(modName);
            auto git = globals.find(modName);
            if (git != globals.end() && git->second.isObjectId()) {
              receiver = git->second;
              instanceObj = heap_.object(receiver.asObjectId());
            } else {
              std::string capModName = modName;
              capModName[0] = static_cast<char>(toupper(static_cast<unsigned char>(capModName[0])));
              git = globals.find(capModName);
              if (git != globals.end() && git->second.isObjectId()) {
                globals[modName] = git->second;
                receiver = git->second;
                instanceObj = heap_.object(receiver.asObjectId());
              }
            }
            if (!instanceObj) {
              for (uint32_t i = 0; i < arg_count; ++i)
                popStack();
              popStack();
              pushStack(Value::makeNull());
              break;
            }
          }
        }
      }
      if (instanceObj) {
        auto it = instanceObj->find(method_name);
        if (it != instanceObj->end()) {
          if (it->second.isHostFuncId()) {
            host_func_idx = it->second.asHostFuncId();
            found_host = true;
            // If this host function wants self (its first param is "self"), force self pass.
            bool wantsSelf = host_function_wants_self_.count(host_func_idx) > 0;
            // Set found_via_module if the object is in globals (likely a module/namespace)
            // BUT NOT if the receiver is a class/struct prototype - those need self passed
            // BUT NOT if the wrapped host function wants self (instance method style)
            bool isClassProto = instanceObj->get("__class") != nullptr ||
                                instanceObj->get("__struct") != nullptr ||
                                instanceObj->get("__is_class") != nullptr;
            // Direct host-fn fields that do not want self are plain
            // callables (namespace fns, $module_closure_ wrappers around
            // module-exported closures): never prepend the receiver.
            // This matches the JIT bridge classifier (JitRuntimeBridges
            // .cpp methodWantsSelf). The old isNamespaceObjectGlobal gate
            // exempted only receivers that happened to be bound to a
            // global, so a wrapper called on an object held in a LOCAL
            // (the normal case inside functions/goroutines) got the
            // object prepended as arg0: TCPConnection._send received the
            // connection object as `data`, every real arg shifted one
            // slot, and socket.hv's ord(null)==110 filled FFI send
            // buffers with 'n' (all HTTP responses were garbage).
            if (!isClassProto && !wantsSelf) {
              found_via_module = true;
            }
          } else if (it->second.isFunctionObjId() || it->second.isClosureId()) {
            vm_func = it->second;
            // Method found as direct field on instance.
            // For class instances (have __class), pass self.
            // For non-class objects: pass self only if the function expects self (first param named
            // "self").
            bool isClassInstance =
                instanceObj->get("__class") != nullptr || instanceObj->get("__struct") != nullptr;
            if (isClassInstance) {
              isInstanceFunc = false; // self will be passed in arg prep
            } else {
              // Check if function's first param is "self"
              bool wantsSelf = false;
              const BytecodeFunction *bf = nullptr;
              if (it->second.isFunctionObjId()) {
                auto funcIdx = it->second.asFunctionObjId();
                if (current_chunk)
                  bf = current_chunk->getFunction(funcIdx);
                if (!bf && main_chunk_)
                  bf = main_chunk_->getFunction(funcIdx);
                if (!bf) {
                  for (auto &pc : persistent_chunks_) {
                    if (pc && pc->getFunction(funcIdx)) {
                      bf = pc->getFunction(funcIdx);
                      break;
                    }
                  }
                }
                if (!bf) {
                  for (auto &[_, mc] : module_chunks_) {
                    if (mc && mc->getFunction(funcIdx)) {
                      bf = mc->getFunction(funcIdx);
                      break;
                    }
                  }
                }
                if (bf) {
                }
              } else if (it->second.isClosureId()) {
                auto *closure = heap_.closure(it->second.asClosureId());
                if (closure && closure->chunk) {
                  bf = closure->chunk->getFunction(closure->function_index);
                }
              }
              if (bf && !bf->param_names.empty() && bf->param_names[0] == "self") {
                wantsSelf = true;
              }
              // Module function detection: if receiver is a module object in globals,
              // don't pass receiver as self (module functions don't expect self)
              if (!wantsSelf && isNamespaceObjectGlobal(receiver.asObjectId())) {
                found_via_module = true;
              }
              isInstanceFunc = !wantsSelf;
            }
          } else if (it->second.isObjectId()) {
            // Check if it's a class prototype (has __is_class = true)
            auto *fieldObj = heap_.object(it->second.asObjectId());
            if (fieldObj) {
              auto *isClassVal = fieldObj->get("__is_class");
              if (isClassVal && isClassVal->isBool() && isClassVal->asBool()) {
                auto *newMethod = fieldObj->get("new");
                if (newMethod && newMethod->isHostFuncId()) {
                  host_func_idx = newMethod->asHostFuncId();
                  found_host = true;
                  // class.new expects (classProto, ...args)
                  isClassNewCall = true;
                  classProtoForNew = it->second;
                }
              }
            }
          }
        }
      }
    }

    if (!found_host && vm_func.isNull() && receiver.isObjectId()) {
      auto *classProto = heap_.object(receiver.asObjectId());
      if (classProto) {
        auto *classVal = classProto->get("__class");
        if (!classVal)
          classVal = classProto->get("__struct");
        if (classVal && classVal->isObjectId()) {
          classProto = heap_.object(classVal->asObjectId());
        } else {
          classProto = nullptr;
        }
      }

      while (classProto) {
        auto *methodVal = classProto->get(method_name);
        if (methodVal) {
          if (methodVal->isHostFuncId()) {
            host_func_idx = methodVal->asHostFuncId();
            found_host = true;
            break;
          } else if (methodVal->isFunctionObjId() || methodVal->isClosureId()) {
            vm_func = *methodVal;
            isInstanceFunc = false;
            break;
          }
        }
        auto *parentVal = classProto->get("__parent");
        if (parentVal && parentVal->isObjectId()) {
          classProto = heap_.object(parentVal->asObjectId());
        } else {
          break;
        }
      }
    }

    // 0.8 Check __class string-based prototype (e.g., "Hotkey" for hotkey objects)
    if (!found_host && vm_func.isNull() && receiver.isObjectId()) {
      auto *recvObj = heap_.object(receiver.asObjectId());
      if (recvObj) {
        auto *classVal = recvObj->get("__class");
        if (classVal && (classVal->isStringValId() || classVal->isStringId())) {
          uint32_t strIdx =
              classVal->isStringValId() ? classVal->asStringValId() : classVal->asStringId();
          auto *classStr = heap_.string(strIdx);
          if (classStr) {
            // Try the class name directly (e.g., "Hotkey")
            auto classIt = prototypes_.find(*classStr);
            if (classIt != prototypes_.end()) {
              auto methodIt = classIt->second.find(method_name);
              if (methodIt != classIt->second.end()) {
                host_func_idx = methodIt->second;
                found_host = true;
              }
            }
            // Also try lowercase
            if (!found_host) {
              std::string lower = *classStr;
              for (auto &c : lower)
                if (c >= 'A' && c <= 'Z')
                  c += 32;
              auto lowerIt = prototypes_.find(lower);
              if (lowerIt != prototypes_.end()) {
                auto methodIt = lowerIt->second.find(method_name);
                if (methodIt != lowerIt->second.end()) {
                  host_func_idx = methodIt->second;
                  found_host = true;
                }
              }
            }
          }
        }
      }
    }

    // 1. Try host prototype (for primitives and built-in object methods)
    if (!found_host && vm_func.isNull()) {
      auto typeIt = prototypes_.find(type_name);
      if (typeIt != prototypes_.end()) {
        auto methodIt = typeIt->second.find(method_name);
        if (methodIt != typeIt->second.end()) {
          host_func_idx = methodIt->second;
          found_host = true;
        }
      }
    }

    // 1.5 Try module object for monkey-patched methods
    if (!found_host && vm_func.isNull()) {
      // Generate capitalized version (e.g., "string" -> "String")
      std::string capName = type_name;
      if (!capName.empty())
        capName[0] = static_cast<char>(std::toupper(capName[0]));

      for (const auto &modName : {type_name, capName}) {
        auto modIt = globals.find(modName);
        if (modIt != globals.end() && modIt->second.isObjectId()) {
          auto *modObj = heap_.object(modIt->second.asObjectId());
          if (modObj) {
            auto *val = modObj->get(method_name);
            if (val) {
              if (val->isHostFuncId()) {
                host_func_idx = val->asHostFuncId();
                found_host = true;
                // Monkey-patched methods in prototypes SHOULD receive 'self', so found_via_module
                // stays false.
                break;
              } else if (val->isFunctionObjId() || val->isClosureId()) {
                vm_func = *val;
                break;
              }
            }
          }
        }
      }
    }

    if (isPipeCall && !found_host && vm_func.isNull()) {
      // 1.6 Script-global fallback: `data |> doubled` where doubled is a
      // script-defined fn. The array prototype has no such method and the
      // array/Array module namespaces don't either; without this the pipeline
      // silently returned null. The receiver is passed as the first argument
      // (the pipe/method semantic), matching how prototypes receive self.
      // Gated on isPipeCall: a plain `x.load(y)` member call must never
      // resolve to a global `load` - the receiver is not an argument of the
      // call the author wrote.
      auto globalIt = globals.find(method_name);
      if (globalIt != globals.end() &&
          (globalIt->second.isFunctionObjId() || globalIt->second.isClosureId() ||
           globalIt->second.isHostFuncId())) {
        vm_func = globalIt->second;
        isInstanceFunc = false;
      }
    }

    if (!found_host && vm_func.isNull()) {
      // Pop args and receiver before pushing null result
      for (uint32_t i = 0; i < arg_count; ++i)
        popStack();
      Value recv = popStack(); // receiver
      // Pipe-stage disambiguation: `x | name` parses as a pipeline whenever
      // name is an identifier (the lexer emits BitwiseOr, but led() re-reads
      // it as pipeline sugar). When the same-named global holds a
      // NON-callable value the author wrote a bitwise-or with a variable -
      // e.g. `(_O_RDONLY | _O_NONBLOCK)` over module-level int constants -
      // and the pipeline path silently yielded null. For a 0-arg pipe stage
      // whose name resolves to a defined non-callable, compute the bitwise
      // or of the two values instead. Unknown names keep the null (could be
      // a module fn not yet imported into these globals).
      if (isPipeCall && arg_count == 0) {
        auto defIt = globals.find(method_name);
        if (defIt != globals.end() && !defIt->second.isFunctionObjId() &&
            !defIt->second.isClosureId() && !defIt->second.isHostFuncId() && receiver.isInt() &&
            defIt->second.isInt()) {
          pushStack(Value(static_cast<int64_t>(receiver.asInt()) |
                          static_cast<int64_t>(defIt->second.asInt())));
          break;
        }
      }
      // A module namespace has a closed member set: every function and
      // constant it publishes is a field of the namespace object. A name
      // that is not among them is a typo or a removed API, not a missing
      // key - so raise instead of resolving to null. Plain-object receivers
      // (and pipe stages) keep null-valued lookup.
      //
      // Resolving to null was actively harmful: `window.getPid()` returned
      // null, and the error surfaced later in whatever consumed it
      // ("__proc.kill() requires a number PID"), naming the consumer
      // instead of the typo. See
      // docs/known-issues/unknown-member-silently-null.md.
      // isModuleNamespace consults the name registry populated at
      // publication (markModuleNamespace), not a hand-maintained list.
      if (!isPipeCall && receiver.isObjectId() && isModuleNamespace(receiver)) {
        std::string ns = moduleNamespaceName(receiver);
        throwError(ns.empty()
                       ? "Unknown member '" + method_name + "' on module namespace"
                       : "Unknown member '" + method_name + "' on module namespace '" + ns +
                             "' (no such host function or module member)");
      }
      pushStack(Value::makeNull());
      break;
    }

    // Pop args and receiver
    std::vector<Value> args2(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args2[arg_count - 1 - i] = popStack();
    }
    Value recv = popStack();

    // Prepare args
    std::vector<Value> all_args;
    if (isClassNewCall) {
      // class.new expects (classProto, ...args)
      all_args.reserve(arg_count + 1);
      all_args.push_back(classProtoForNew);
      all_args.insert(all_args.end(), args2.begin(), args2.end());
    } else if (isInstanceFunc || found_via_module) {
      all_args = args2;
    } else {
      all_args.reserve(arg_count + 1);
      all_args.push_back(recv);
      all_args.insert(all_args.end(), args2.begin(), args2.end());
    }

    if (found_host) {
      if (host_func_idx < host_function_names_.size()) {
        std::string resolved_name = host_function_names_[host_func_idx];
        auto fnIt = host_functions.find(resolved_name);
        if (fnIt != host_functions.end()) {
          Value result = fnIt->second(all_args);
          if (budget_unwind_no_result_) {
            // A module wrapper transferred a Havel throw to an outer handler.
            // Match doCall/doTailCall: consume the placeholder suppression
            // here instead of leaking it into the next unrelated host call.
            budget_unwind_no_result_ = false;
          } else {
            pushStack(result);
          }
          if (hot_func_cb_) {
            if (currentFrame().ip < currentFrame().function->type_feedback.size()) {
              currentFrame().function->type_feedback[currentFrame().ip].result_type_mask |=
                  getFeedbackMask(result);
            }
          }
        } else {
          pushStack(Value::makeNull());
        }
      } else {
        pushStack(Value::makeNull());
      }
    } else {
      // Call VM function
      doCall(vm_func, all_args);
    }

    // Check for suspension after host function call (e.g., channel.receive suspending).
    // NOTE: do NOT advance the frame IP here. Every caller of executeInstruction
    // already advances past the current instruction when the frame IP is still
    // pointing at it:
    //   - fast path op_default pre-advances frm.ip before calling executeInstruction,
    //     so an advance here double-advances (37 -> 38 -> 39) and the suspended
    //     fiber resumes at the WRONG instruction with a mismatched stack
    //     (observed: "Stack underflow in function '__main__' at IP 41").
    //   - slow path runDispatchLoop and executeOneStep advance conditionally
    //     (frame.ip == saved_ip) in their suspension handling, which covers
    //     this instruction too.
    if (suspension_requested_) {
      break; // Return to caller to process suspension
    }
    // Also check for Pending result from host function (e.g., async module functions)
    if (parkIfPendingCallResult()) {
      break;
    }
    break;
  }

  case OpCode::CALL_METHOD_SPREAD: {
    if (instruction.operands.size() != 3 || !instruction.operands[0].isStringValId() ||
        !instruction.operands[1].isInt() || !instruction.operands[2].isInt()) {
      COMPILER_THROW("CALL_METHOD_SPREAD expects operands: <string method_name, uint32 lit_before, "
                     "uint32 lit_after>");
    }

    uint32_t strIndex = instruction.operands[0].asStringValId();
    const auto &cf_cmsp = currentFrame();
    const BytecodeChunk *resolveChunkCMSP = cf_cmsp.chunk ? cf_cmsp.chunk : current_chunk;
    std::string method_name;
    if (resolveChunkCMSP) {
      method_name = resolveChunkCMSP->getString(strIndex);
    }
    method_name = operatorSymbolToMethodName(method_name);
    uint32_t lit_before = instruction.operands[1].asInt();
    uint32_t lit_after = instruction.operands[2].asInt();

    if (stack.size() < lit_before + lit_after + 2) {
      COMPILER_THROW("Stack underflow during CALL_METHOD_SPREAD");
    }

    // Pop lit_after args (in reverse order)
    std::vector<Value> after_args(lit_after);
    for (uint32_t i = 0; i < lit_after; ++i) {
      after_args[lit_after - 1 - i] = popStack();
    }

    // Pop and expand spread array
    Value array_val = popStack();
    std::vector<Value> spread_elements;
    if (array_val.isArrayId()) {
      auto *arr = heap_.array(array_val.asArrayId());
      if (arr) {
        spread_elements.reserve(arr->size());
        for (auto &elem : *arr) {
          spread_elements.push_back(elem);
        }
      }
    }

    // Pop lit_before args (in reverse order)
    std::vector<Value> before_args(lit_before);
    for (uint32_t i = 0; i < lit_before; ++i) {
      before_args[lit_before - 1 - i] = popStack();
    }

    // Pop receiver
    Value receiver = popStack();

    // Combine: lit_before + expanded + lit_after
    std::vector<Value> all_args;
    all_args.reserve(lit_before + spread_elements.size() + lit_after);
    for (auto &a : before_args)
      all_args.push_back(a);
    for (auto &a : spread_elements)
      all_args.push_back(a);
    for (auto &a : after_args)
      all_args.push_back(a);

    // Determine type name for dispatch
    std::string type_name;
    uint32_t host_func_idx = 0;
    bool found_host = false;
    bool found_via_module = false;
    bool isInstanceFunc = false;
    Value vm_func = Value::makeNull();
    if (receiver.isStringValId() || receiver.isStringId() || receiver.isRegexValId()) {
      type_name = "string";
    } else if (receiver.isInt()) {
      type_name = "int";
    } else if (receiver.isDouble()) {
      type_name = "float";
    } else if (receiver.isBool()) {
      type_name = "bool";
    } else if (receiver.isArrayId()) {
      type_name = "array";
    } else if (receiver.isObjectId()) {
      type_name = "object";
    } else if (receiver.isSetId()) {
      type_name = "set";
    } else if (receiver.isThreadId()) {
      type_name = "thread";
    } else if (receiver.isIntervalId()) {
      type_name = "interval";
    } else if (receiver.isTimeoutId()) {
      type_name = "timeout";
    } else if (receiver.isChannelId()) {
      {
        ::havel::info("[CALL_METHOD] receiver is channel, method={}", method_name);
      }
      type_name = "channel";
    } else if (receiver.isRangeId()) {
      type_name = "range";
    } else if (receiver.isHostFuncId()) {
      std::string receiver_name;
      if (receiver.asHostFuncId() < host_function_names_.size()) {
        receiver_name = host_function_names_[receiver.asHostFuncId()];
      }
      std::string dotted_name = receiver_name + "." + method_name;
      for (size_t i = 0; i < host_function_names_.size(); ++i) {
        if (host_function_names_[i] == dotted_name) {
          host_func_idx = static_cast<uint32_t>(i);
          found_host = true;
          found_via_module = true;
          break;
        }
      }
      if (!found_host) {
        pushStack(Value::makeNull());
        break;
      }
    } else {
      pushStack(Value::makeNull());
      break;
    }

    // 0. Object instance field lookup
    if (receiver.isObjectId()) {
      auto *instanceObj = heap_.object(receiver.asObjectId());
      if (instanceObj) {
        auto *lazyFlag = instanceObj->get("__lazy__");
        if (lazyFlag && lazyFlag->isBool() && lazyFlag->asBool()) {
          auto *modNameVal = instanceObj->get("__module__");
          std::string modName;
          if (modNameVal) {
            if (modNameVal->isStringId()) {
              if (auto *s = heap_.string(modNameVal->asStringId()))
                modName = *s;
            } else if (modNameVal->isStringValId() && current_chunk) {
              modName = current_chunk->getString(modNameVal->asStringValId());
            }
          }
          if (!modName.empty()) {
            ensureModuleLoaded(modName);
            auto git = globals.find(modName);
            if (git != globals.end() && git->second.isObjectId()) {
              receiver = git->second;
              instanceObj = heap_.object(receiver.asObjectId());
            } else {
              std::string capModName = modName;
              capModName[0] = static_cast<char>(toupper(static_cast<unsigned char>(capModName[0])));
              git = globals.find(capModName);
              if (git != globals.end() && git->second.isObjectId()) {
                globals[modName] = git->second;
                receiver = git->second;
                instanceObj = heap_.object(receiver.asObjectId());
              }
            }
            if (!instanceObj) {
              pushStack(Value::makeNull());
              break;
            }
          }
        }
        if (instanceObj) {
          auto it = instanceObj->find(method_name);
          if (it != instanceObj->end()) {
            if (it->second.isHostFuncId()) {
              host_func_idx = it->second.asHostFuncId();
              found_host = true;
              bool isClassProto = instanceObj->get("__class") != nullptr ||
                                  instanceObj->get("__struct") != nullptr ||
                                  instanceObj->get("__is_class") != nullptr;
              // Same rule as CALL_METHOD's direct-field arm (see there): a
              // host-fn field that does not want self never receives the
              // receiver, regardless of whether the receiver object is bound
              // to a global. Keeps CALL_METHOD_SPREAD in parity with
              // CALL_METHOD and the JIT bridge classifier.
              bool wantsSelfSpread = host_function_wants_self_.count(host_func_idx) > 0;
              if (!isClassProto && !wantsSelfSpread) {
                found_via_module = true;
              }
            } else if (it->second.isFunctionObjId() || it->second.isClosureId()) {
              vm_func = it->second;
              bool isClassInstance =
                  instanceObj->get("__class") != nullptr || instanceObj->get("__struct") != nullptr;
              isInstanceFunc = !isClassInstance;
            }
          }
        }
      }

      // 0.5 Check __class/__struct prototype
      if (!found_host && vm_func.isNull() && receiver.isObjectId()) {
        auto *classProto = heap_.object(receiver.asObjectId());
        if (classProto) {
          auto *classVal = classProto->get("__class");
          if (!classVal)
            classVal = classProto->get("__struct");
          if (classVal && classVal->isObjectId()) {
            classProto = heap_.object(classVal->asObjectId());
          } else {
            classProto = nullptr;
          }
        }
        while (classProto) {
          auto *methodVal = classProto->get(method_name);
          if (methodVal) {
            if (methodVal->isHostFuncId()) {
              host_func_idx = methodVal->asHostFuncId();
              found_host = true;
              break;
            } else if (methodVal->isFunctionObjId() || methodVal->isClosureId()) {
              vm_func = *methodVal;
              isInstanceFunc = false;
              break;
            }
          }
          auto *parentVal = classProto->get("__parent");
          if (parentVal && parentVal->isObjectId()) {
            classProto = heap_.object(parentVal->asObjectId());
          } else {
            break;
          }
        }
      }

      // 0.8 String-based class prototype
      if (!found_host && vm_func.isNull() && receiver.isObjectId()) {
        auto *recvObj = heap_.object(receiver.asObjectId());
        if (recvObj) {
          auto *classVal = recvObj->get("__class");
          if (classVal && (classVal->isStringValId() || classVal->isStringId())) {
            uint32_t strIdx =
                classVal->isStringValId() ? classVal->asStringValId() : classVal->asStringId();
            auto *classStr = heap_.string(strIdx);
            if (classStr) {
              auto classIt = prototypes_.find(*classStr);
              if (classIt != prototypes_.end()) {
                auto methodIt = classIt->second.find(method_name);
                if (methodIt != classIt->second.end()) {
                  host_func_idx = methodIt->second;
                  found_host = true;
                }
              }
              if (!found_host) {
                std::string lower = *classStr;
                for (auto &c : lower)
                  if (c >= 'A' && c <= 'Z')
                    c += 32;
                auto lowerIt = prototypes_.find(lower);
                if (lowerIt != prototypes_.end()) {
                  auto methodIt = lowerIt->second.find(method_name);
                  if (methodIt != lowerIt->second.end()) {
                    host_func_idx = methodIt->second;
                    found_host = true;
                  }
                }
              }
            }
          }
        }
      }
    }

    // 1. Host prototype
    if (!found_host && vm_func.isNull()) {
      auto typeIt = prototypes_.find(type_name);
      if (typeIt != prototypes_.end()) {
        auto methodIt = typeIt->second.find(method_name);
        if (methodIt != typeIt->second.end()) {
          host_func_idx = methodIt->second;
          found_host = true;
        }
      }
    }

    // 1.5 Module object monkey-patched methods
    if (!found_host && vm_func.isNull()) {
      std::string capName = type_name;
      if (!capName.empty())
        capName[0] = static_cast<char>(toupper(capName[0]));
      for (const auto &modName : {type_name, capName}) {
        auto modIt = globals.find(modName);
        if (modIt != globals.end() && modIt->second.isObjectId()) {
          auto *modObj = heap_.object(modIt->second.asObjectId());
          if (modObj) {
            auto *val = modObj->get(method_name);
            if (val) {
              if (val->isHostFuncId()) {
                host_func_idx = val->asHostFuncId();
                found_host = true;
                break;
              } else if (val->isFunctionObjId() || val->isClosureId()) {
                vm_func = *val;
                break;
              }
            }
          }
        }
      }
    }

    if (!found_host && vm_func.isNull()) {
      pushStack(Value::makeNull());
      break;
    }

    // Prepare args
    std::vector<Value> call_args;
    uint32_t arg_count = static_cast<uint32_t>(all_args.size());
    if (isInstanceFunc || found_via_module) {
      call_args = all_args;
    } else {
      call_args.reserve(arg_count + 1);
      call_args.push_back(receiver);
      call_args.insert(call_args.end(), all_args.begin(), all_args.end());
    }

    if (found_host) {
      if (host_func_idx < host_function_names_.size()) {
        std::string resolved_name = host_function_names_[host_func_idx];
        auto fnIt = host_functions.find(resolved_name);
        if (fnIt != host_functions.end()) {
          ::havel::debug("[CALL_METHOD] invoking host fn '{}' args={}", resolved_name,
                         all_args.size());
          Value result = fnIt->second(call_args);
          if (budget_unwind_no_result_) {
            budget_unwind_no_result_ = false;
          } else {
            pushStack(result);
          }
          if (hot_func_cb_) {
            if (currentFrame().ip < currentFrame().function->type_feedback.size()) {
              currentFrame().function->type_feedback[currentFrame().ip].result_type_mask |=
                  getFeedbackMask(result);
            }
          }
        } else {
          pushStack(Value::makeNull());
        }
      } else {
        pushStack(Value::makeNull());
      }
    } else {
      doCall(vm_func, call_args);
    }
    break;
  }

  case OpCode::CALL_SUPER: {
    // CALL_SUPER: operands are [method_name, arg_count]
    // Pops args from stack, looks up parent class method, calls it
    if (instruction.operands.size() != 2 || !instruction.operands[0].isStringValId() ||
        !instruction.operands[1].isInt()) {
      COMPILER_THROW("CALL_SUPER expects operands: <string "
                     "method_name, uint32 arg_count>");
    }

    const std::string &method_name =
        current_chunk ? current_chunk->getString(instruction.operands[0].asStringValId())
                      : instruction.operands[0].toString();
    uint32_t arg_count = instruction.operands[1].asInt();

    if (stack.size() < static_cast<size_t>(arg_count)) {
      COMPILER_THROW("Stack underflow during CALL_SUPER");
    }

    // Pop arguments from stack
    std::vector<Value> args = takeCallArgScratch();
    args.resize(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
      args[arg_count - 1 - i] = popStack();
    }

    // Get current 'this' from local scope (slot 0 typically)
    size_t base = currentFrame().locals_base;
    if (base >= locals.size()) {
      COMPILER_THROW("CALL_SUPER: locals_base out of range");
    }
    Value this_value = this->loadLocalRouted(base);

    // Find the parent class method using the prototype chain
    // For now, emit as a host function call with special prefix
    // Full implementation needs parent method lookup via heap_.findClassMethod
    std::string super_method_name = "super." + method_name;

    // Prepend 'this' to args
    args.insert(args.begin(), this_value);

    // Call as host function - runtime will need to resolve via parent class
    pushStack(invokeHostFunction(super_method_name, static_cast<uint32_t>(args.size())));
    break;
  }

  case OpCode::STRUCT_NEW: {
    if (instruction.operands.size() != 2 || !instruction.operands[0].isStringValId() ||
        !instruction.operands[1].isInt()) {
      COMPILER_THROW("STRUCT_NEW expects operands: <string type, uint32 argc>");
    }
    const uint32_t argc = instruction.operands[1].asInt();
    if (stack.size() < argc) {
      COMPILER_THROW("STRUCT_NEW stack underflow");
    }
    std::vector<Value> args(argc + 1);
    args[0] = Value::makeStringValId(instruction.operands[0].asStringValId());
    for (uint32_t i = 0; i < argc; ++i) {
      args[argc - i] = popStack();
    }
    pushStack(invokeHostFunctionDirect("struct.new", args));
    break;
  }

  case OpCode::STRUCT_GET: {
    if (instruction.operands.size() != 1 || !instruction.operands[0].isStringValId()) {
      COMPILER_THROW("STRUCT_GET expects operand: <string field>");
    }
    if (!current_chunk) {
      COMPILER_THROW("STRUCT_GET requires active chunk");
    }
    Value instance = popStack();
    Value field = Value::makeStringValId(instruction.operands[0].asStringValId());
    pushStack(invokeHostFunctionDirect("struct.get", {instance, field}));
    break;
  }

  case OpCode::STRUCT_SET: {
    if (instruction.operands.size() != 1 || !instruction.operands[0].isStringValId()) {
      COMPILER_THROW("STRUCT_SET expects operand: <string field>");
    }
    Value value = popStack();
    Value instance = popStack();
    Value field = Value::makeStringValId(instruction.operands[0].asStringValId());
    pushStack(invokeHostFunctionDirect("struct.set", {instance, field, value}));
    break;
  }

  case OpCode::PROT_CHECK: {
    if (instruction.operands.size() != 1 || !instruction.operands[0].isStringValId()) {
      COMPILER_THROW("PROT_CHECK expects operand: <string protocol>");
    }
    if (!current_chunk) {
      COMPILER_THROW("PROT_CHECK requires active chunk");
    }
    Value value = popStack();
    const std::string proto = current_chunk->getString(instruction.operands[0].asStringValId());
    std::string typeName = getTypeName(value);
    if (typeImplementsProtocol(typeName, proto)) {
      pushStack(Value::makeBool(true));
    } else {
      pushStack(Value::makeBool(false));
    }
    break;
  }

  case OpCode::PROT_CAST: {
    if (instruction.operands.size() != 1 || !instruction.operands[0].isStringValId()) {
      COMPILER_THROW("PROT_CAST expects operand: <string protocol>");
    }
    if (!current_chunk) {
      COMPILER_THROW("PROT_CAST requires active chunk");
    }
    Value value = popStack();
    const std::string proto = current_chunk->getString(instruction.operands[0].asStringValId());
    std::string typeName = getTypeName(value);
    pushStack(typeImplementsProtocol(typeName, proto) ? value : Value::makeNull());
    break;
  }

  case OpCode::RETURN: {
    this->doReturn();
    break;
  }

  case OpCode::TRY_ENTER: {
    if (instruction.operands.size() < 1 || !instruction.operands[0].isInt()) {
      COMPILER_THROW("TRY_ENTER expects catch ip operand");
    }
    const uint32_t catch_ip = instruction.operands[0].asInt();
    uint32_t finally_ip = 0;
    if (instruction.operands.size() >= 2 && instruction.operands[1].isInt()) {
      finally_ip = instruction.operands[1].asInt();
    }
    currentFrame().try_stack.push_back(TryHandler{.catch_ip = catch_ip,
                                                  .finally_ip = finally_ip,
                                                  .finally_return_ip = 0,
                                                  .stack_depth = stack.size()});
    break;
  }

  case OpCode::TRY_EXIT: {
    if (!currentFrame().try_stack.empty()) {
      currentFrame().try_stack.pop_back();
    }
    break;
  }

  case OpCode::LOAD_EXCEPTION: {
    if (has_current_exception_) {
      pushStack(current_exception_);
    } else {
      pushStack(nullptr);
    }
    break;
  }

  case OpCode::THROW: {
    Value thrown = popStack();
    throw ScriptThrow{std::move(thrown)};
  }

  case OpCode::CLOSURE: {
    if (instruction.operands.empty())
      COMPILER_THROW("CLOSURE: no operands");
    uint32_t function_index = instruction.operands[0].asInt();
    const auto *target = current_chunk->getFunction(function_index);
    if (!target) {
      COMPILER_THROW("CLOSURE references unknown function index");
    }

    // std::cerr << "[DEBUG CLOSURE] func=" << target->name << " upvalues.size=" <<
    // target->upvalues.size() << std::flush << std::endl;
    for (size_t i = 0; i < target->upvalues.size(); ++i) {
      // std::cerr << "  upvalue[" << i << "] index=" << target->upvalues[i].index << "
      // captures_local=" << target->upvalues[i].captures_local << std::flush << std::endl;
    }

    GCHeap::RuntimeClosure closure;
    closure.function_index = function_index;
    closure.upvalues.reserve(target->upvalues.size());
    for (const auto &descriptor : target->upvalues) {
      if (descriptor.captures_local) {
        // Boxed capture: the cell is born CLOSED and owns the value from
        // here on (boxLocal moves the slot's current value into it). The
        // defining function's local accesses route through the same cell
        // via loadLocalRouted/storeLocalRouted, so a goroutine spawned on
        // this closure writes a cell the parent reads - not a frame slot
        // its fiber snapshot owns.
        uint32_t abs = this->toAbsoluteLocal(descriptor.index);
        closure.upvalues.push_back(this->boxLocal(abs, descriptor.index));
      } else {
        uint32_t parent_closure_id = currentFrame().closure_id;
        if (parent_closure_id == 0) {
          COMPILER_THROW("CLOSURE tried to capture upvalue without parent closure");
        }
        auto *parent_closure = heap_.closure(parent_closure_id);
        if (!parent_closure) {
          COMPILER_THROW("Parent closure not found for CLOSURE");
        }
        if (descriptor.index >= parent_closure->upvalues.size()) {
          COMPILER_THROW("CLOSURE upvalue index out of range (func=" + target->name +
                         " upvalue_idx=" + std::to_string(descriptor.index) + " parent_closure=" +
                         std::to_string(parent_closure_id) + " parent_upvalues_size=" +
                         std::to_string(parent_closure->upvalues.size()) +
                         " captures_local=" + std::to_string(target->upvalues.size()));
        }
        closure.upvalues.push_back(parent_closure->upvalues[descriptor.index]);
      }
    }

    std::shared_ptr<std::unordered_map<std::string, Value>> closure_globals;
    if (main_chunk_ && current_chunk != main_chunk_.get()) {
      // For module chunks, share the module's authoritative globals dict
      // instead of copying vm.globals. Closures created here must observe
      // writes done by sibling module functions (e.g. pratt::pos incremented
      // inside nud so parseExpr sees the new position on its next ::pos
      // read). Sharing one dict pointer across all closures in a module
      // keeps :: globals coherent. Resolution order: the parent frame's
      // module_globals, then the chunk registry (the post-__main__ map every
      // re-pointed closure and $module_fn_ wrapper carries). The old
      // last-resort ambient COPY was the snapshot-fork bug: every closure
      // created under a module-load-time parent chain (whose top-level
      // closures carry module_globals=nullptr by design) got a PRIVATE
      // stale copy - lazily-built module state (pratt's BP_TABLE) then
      // forked per copy, and a reader racing a rebuild saw a half-built
      // table (tiered self-hosted parse silently mis-associated
      // expressions). A registered chunk never falls back to a copy.
      uint32_t parent_cid = currentFrame().closure_id;
      if (parent_cid != 0) {
        auto *pclosure = heap_.closure(parent_cid);
        if (pclosure && pclosure->module_globals) {
          closure_globals = pclosure->module_globals;
        }
      }
      if (!closure_globals) {
        closure_globals = moduleGlobalsForChunk(current_chunk);
      }
      if (!closure_globals) {
        closure_globals = std::make_shared<std::unordered_map<std::string, Value>>(globals);
      }
    }

    // Pin the chunk so the closure's raw `chunk` pointer cannot dangle when
    // main_chunk_ / persistent_chunks_ get replaced on script reload.
    std::shared_ptr<BytecodeChunk> chunk_pin = findOwningChunk(current_chunk);
    if (!chunk_pin && current_chunk) {
      // If the VM has no shared_ptr for current_chunk, the closure cannot be
      // safely stored across chunk replacements. Fall back to current main_chunk_
      // if plausible (same pointer) so we still get a pin when possible.
      if (main_chunk_.get() == current_chunk)
        chunk_pin = main_chunk_;
    }
    // Inherit chunk_ref from parent closure if we're inside one and the local
    // pin somehow failed (defensive - keeps nested closures safe across reloads).
    if (!chunk_pin) {
      uint32_t parent_closure_id = currentFrame().closure_id;
      if (parent_closure_id != 0) {
        if (auto *pc = heap_.closure(parent_closure_id)) {
          chunk_pin = pc->chunk_ref;
        }
      }
    }

    pushStack(Value::makeClosureId(
        heap_
            .allocateClosure(GCHeap::RuntimeClosure{.function_index = closure.function_index,
                                                    .chunk_index = 0,
                                                    .chunk = current_chunk,
                                                    .chunk_ref = std::move(chunk_pin),
                                                    .module_globals = std::move(closure_globals),
                                                    .upvalues = std::move(closure.upvalues)})
            .id));
    break;
  }

    if (execCollectionOp(instruction))
      break;

  default:
    return false;
  }
  return true;
}

} // namespace havel::compiler
