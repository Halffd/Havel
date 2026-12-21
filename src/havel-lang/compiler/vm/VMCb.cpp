#include "VM.hpp"
#include "VMInternals.hpp"
#include "../../../utils/Logger.hpp"
#include "../../runtime/concurrency/Thread.hpp"
#include "../../runtime/concurrency/Fiber.hpp"
#include "../../runtime/concurrency/Scheduler.hpp"
#include "../runtime/EventQueue.hpp"

namespace havel::compiler {

// ============================================================================
// Callback System - VM owns closures, systems use opaque IDs
// ============================================================================

CallbackId VM::registerCallback(const Value &closure) {
  // Accept both ClosureRef and FunctionObject
  if (!closure.isClosureId() && !closure.isFunctionObjId()) {
    COMPILER_THROW("registerCallback expects a closure or function");
  }

  // Close open upvalue cells now, while the creating frame's locals are
  // still mapped (same discipline as spawnGoroutine): a callback can be
  // invoked long after its creating frame returned - e.g. a timeout
  // closure capturing a fn parameter - and an open cell would read the
  // spawning frame's locals region, which is recycled by then. Closing
  // captures the current value so the callback sees the creating scope's
  // state. Without this, timer callbacks observed captured variables as
  // null (test: f=fn(x){ timeout 50 { res = x } }).
  if (closure.isClosureId()) {
    closeOpenUpvaluesForSpawn(closure.asClosureId());
  }

  // Pin the closure as an external root (GC will not collect it)
  CallbackId id = static_cast<CallbackId>(pinExternalRoot(closure, "registerCallback"));

  if (id == INVALID_CALLBACK_ID) {
    COMPILER_THROW("Failed to register callback - invalid ID");
  }

  // Record the pin so ~VM can release it. Without this, a binding still
  // live at shutdown (hotkey action/condition closure, event-listener
  // callback) kept its external root for the whole process and the
  // shutdown drain left it pinned.
  callback_root_ids_.insert(id);

  return id;
}

Value VM::invokeCallback(CallbackId id, const std::vector<Value> &args) {
  assertVMThread("invokeCallback");
  if (id == INVALID_CALLBACK_ID) {
    COMPILER_THROW("invokeCallback called with invalid callback ID");
  }

  // Get the closure from external roots
  auto closureValue = externalRootValue(id);
  if (!closureValue.has_value()) {
    COMPILER_THROW("invokeCallback: callback not found (may have been released)");
  }

  // Call the closure and return result
  return call(*closureValue, args);
}

uint32_t VM::spawnGoroutine(const Value &callee, const std::vector<Value> &args) {
  assertVMThread("spawnGoroutine");
  if (!scheduler_) {
    ::havel::warn("[VM] spawnGoroutine: No scheduler available");
    return 0;
  }
  if (!callee.isFunctionObjId() && !callee.isClosureId()) {
    ::havel::warn("[VM] spawnGoroutine: Callee is not a function or closure");
    return 0;
  }

  if (trace_scheduler_) {
    traceScheduler(
        std::format("Spawning goroutine: callee={}, args={}", callee.toString(), args.size()));
  }

  // Normalize to a closure pinned to its owning chunk. Scheduler stores this
  // Value as the goroutine's identity; startGoroutineCall resolves the rest.
  Value spawn_value = pinCallableAsClosure(callee);
  if (spawn_value.isNull()) {
    ::havel::warn("[VM] spawnGoroutine: could not resolve chunk for callable");
    return 0;
  }

  // The goroutine will execute with a fresh locals array (startGoroutineCall
  // clears VM locals and the goroutine frame's locals_base is its own). Any
  // OPEN upvalue cell captured by the spawned closure points into the
  // SPAWNING frame's locals region (locals_base + open_index); once the
  // goroutine runs, those indices read the goroutine's own locals - garbage
  // (e.g. a captured closure slot resolving to the goroutine's loop counter
  // int). Close the open cells now: capture the current value so the
  // goroutine sees the spawning scope's state. Cells stay shared with any
  // sibling closures (STORE_UPVALUE writes closed_value), so captures remain
  // coherent for the common read case.
  if (spawn_value.isClosureId()) {
    closeOpenUpvaluesForSpawn(spawn_value.asClosureId());
  }

  // Capture the globals in scope at spawn time keyed by the goroutine's
  // closure id. Scheduler stores this Value as the goroutine's identity;
  // startGoroutineCall resolves the rest so it resolves globals against the
  // right module scope, even if the closure's module_globals is later
  // reassigned by module-cache fixup.
  if (spawn_value.isClosureId()) {
    uint32_t cid = spawn_value.asClosureId();
    // Snapshot the spawned closure's OWN scope, not the caller's ambient.
    // Spawn can happen from inside a module function (e.g. async_mod.go),
    // where ambient globals is that module's sidecar; a script closure's
    // imports (STORE_GLOBAL from `use { x } from "m"`) live in the script
    // globals and would be missing from the wrong-map snapshot.
    std::shared_ptr<std::unordered_map<std::string, Value>> snapshot_src;
    auto *closure = heap_.closure(cid);
    if (closure && closure->module_globals) {
      snapshot_src =
          std::make_shared<std::unordered_map<std::string, Value>>(*closure->module_globals);
    } else {
      snapshot_src = std::make_shared<std::unordered_map<std::string, Value>>(globals);
    }
    spawn_globals_snapshot_[cid] = std::move(snapshot_src);
  }

  return scheduler_->spawn(spawn_value, args, "async-task");
}

uint32_t VM::spawnCallback(CallbackId id, const std::vector<Value> &args) {
  assertVMThread("spawnCallback");
  auto closure = externalRootValue(id);
  if (!closure) {
    ::havel::warn("[VM] spawnCallback: Callback {} not found", id);
    return 0;
  }
  return spawnGoroutine(*closure, args);
}

uint32_t VM::spawnCallback(CallbackId id, FiberPriority priority, const std::vector<Value> &args) {
  assertVMThread("spawnCallback");
  if (!scheduler_) {
    ::havel::warn("[VM] spawnCallback: No scheduler available");
    return 0;
  }

  auto closure = externalRootValue(id);
  if (!closure) {
    ::havel::warn("[VM] spawnCallback: Callback {} not found", id);
    return 0;
  }
  if (!closure->isFunctionObjId() && !closure->isClosureId()) {
    ::havel::warn("[VM] spawnCallback: Callback is not a function or closure");
    return 0;
  }

  Value spawn_value = pinCallableAsClosure(*closure);
  if (spawn_value.isNull()) {
    ::havel::warn("[VM] spawnCallback: could not resolve chunk for callable");
    return 0;
  }

  // Close open upvalue cells before the goroutine runs on its own locals
  // (see spawnGoroutine for the reasoning).
  if (spawn_value.isClosureId()) {
    closeOpenUpvaluesForSpawn(spawn_value.asClosureId());
  }

  ::havel::debug("[VM] spawnCallback: id={} priority={} args={}", id, (int)priority, args.size());

  uint32_t gid = scheduler_->spawn(spawn_value, args, "hotkey-callback", priority);
  ::havel::debug("[VM] spawnCallback: created gid={} for callback id={}", gid, id);
  return gid;
}

uint32_t VM::createPersistentHotkeyCallback(CallbackId id, FiberPriority priority,
                                            const std::vector<Value> &args, HotkeyPolicy policy,
                                            const std::string &alias) {
  assertVMThread("createPersistentHotkeyCallback");
  if (!scheduler_) {
    ::havel::warn("[VM] createPersistentHotkeyCallback: No scheduler available");
    return 0;
  }

  auto closure = externalRootValue(id);
  if (!closure) {
    ::havel::warn("[VM] createPersistentHotkeyCallback: Callback {} not found", id);
    return 0;
  }
  if (!closure->isFunctionObjId() && !closure->isClosureId()) {
    ::havel::warn("[VM] createPersistentHotkeyCallback: Callback is not a function or closure");
    return 0;
  }

  Value spawn_value = pinCallableAsClosure(*closure);
  if (spawn_value.isNull()) {
    ::havel::warn("[VM] createPersistentHotkeyCallback: could not resolve chunk for callable");
    return 0;
  }

  // Close open upvalue cells before the goroutine runs on its own locals
  // (see spawnGoroutine for the reasoning).
  if (spawn_value.isClosureId()) {
    closeOpenUpvaluesForSpawn(spawn_value.asClosureId());
  }

  uint32_t gid = scheduler_->spawn(spawn_value, args, "hotkey-persistent", priority);

  auto *g = scheduler_->get(gid);
  if (g) {
    g->persistent = true;
    g->hotkey_callable = spawn_value;
    g->hotkey_args = args;
    g->hotkey_policy = policy;
    g->hotkey_alias = alias;

    auto thunk = buildDirectCallThunk(id);
    if (!thunk.calls.empty()) {
      g->hotkey_direct_thunk = true;
      g->hotkey_callback_id = id;
      storeDirectCallThunk(id, std::move(thunk));
    }
    // Park immediately: set Suspended + HotkeyWait and remove from any
    // priority queue. spawn() pushed this goroutine to hotkey_queue_
    // (state=Created); without removal it would sit there as Suspended
    // indefinitely, inflating hotkey_queue_ to N persistent registrations
    // and making hasRunnableFibers()/pickNext() O(N) per scheduler tick
    // even when no hotkey is actually runnable. wakeHotkey() re-enqueues
    // on trigger, so the goroutine only needs to be discoverable via
    // goroutines_ (by id/alias), not via the run queues.
    if (g->fiber) {
      g->fiber->state = FiberState::SUSPENDED;
      g->fiber->suspended_reason = SuspensionReason::HOTKEY_WAIT;
    }
    scheduler_->suspend(g, Scheduler::SuspensionReason::HotkeyWait);
    ::havel::debug("[VM] createPersistentHotkeyCallback: gid={} persistent (parked, de-queued)",
                   gid);
  }

  return gid;
}

void VM::releaseCallback(CallbackId id) {
  if (id == INVALID_CALLBACK_ID) {
    return; // Nothing to release
  }

  // Drop the shutdown-drain record: the binding is gone, so the drain must
  // not try to release it again (unpin is idempotent, but keeping the set
  // accurate keeps it from growing with every register/remove cycle).
  callback_root_ids_.erase(id);

  // Unpin the external root (GC can now collect it)
  unpinExternalRoot(id);
}

bool VM::isValidCallback(CallbackId id) const {
  if (id == INVALID_CALLBACK_ID) {
    return false;
  }

  return externalRootValue(id).has_value();
}

// Pin a timeout callback closure by timeout_id so it stays alive until the
// timer fires or is cancelled. The closure is stored in the
// timeout_captured_closures_ map keyed by timeout_id, which is already
// scanned as a GC root via collectExtraRoots().
CallbackId VM::pinTimeoutClosure(uint32_t timeout_id, const Value &closure) {
  if (!closure.isClosureId() && !closure.isFunctionObjId()) {
    COMPILER_THROW("pinTimeoutClosure expects a closure or function");
  }

  CallbackId id = registerCallback(closure);
  timeout_captured_closures_[timeout_id] = id;
  return id;
}

void VM::releaseTimeoutClosure(uint32_t timeout_id) {
  auto it = timeout_captured_closures_.find(timeout_id);
  if (it != timeout_captured_closures_.end()) {
    releaseCallback(it->second);
    timeout_captured_closures_.erase(it);
  }
}

void VM::releaseIntervalClosure(uint32_t interval_id) {
  auto it = interval_captured_closures_.find(interval_id);
  if (it != interval_captured_closures_.end()) {
    releaseCallback(it->second);
    interval_captured_closures_.erase(it);
  }
}

bool VM::isTimeoutClosurePinned(uint32_t timeout_id) const {
  return timeout_captured_closures_.find(timeout_id) != timeout_captured_closures_.end();
}

DirectCallThunk VM::buildDirectCallThunk(CallbackId id) {
  auto closureVal = externalRootValue(id);
  if (!closureVal)
    return {};

  uint32_t function_index = 0;
  const BytecodeChunk *chunk = current_chunk;

  if (closureVal->isFunctionObjId()) {
    function_index = closureVal->asFunctionObjId();
  } else if (closureVal->isClosureId()) {
    auto *closure_obj = heap_.closure(closureVal->asClosureId());
    if (!closure_obj)
      return {};
    function_index = closure_obj->function_index;
    if (closure_obj->chunk)
      chunk = closure_obj->chunk;
  } else {
    return {};
  }

  if (!chunk)
    return {};
  const auto *func = chunk->getFunction(function_index);
  if (!func) {
    if (main_chunk_)
      func = main_chunk_->getFunction(function_index);
    if (!func)
      return {};
  }

  DirectCallThunk thunk;
  std::vector<std::optional<Value>> sim;
  bool ok = true;

  auto pushConst = [&](uint32_t idx) {
    if (idx < func->constants.size()) {
      sim.push_back(func->constants[idx]);
    } else {
      ok = false;
    }
  };

  for (auto &instr : func->instructions) {
    if (!ok)
      break;

    switch (instr.opcode) {
    case OpCode::LOAD_CONST:
      if (instr.operands.empty() || !instr.operands[0].isInt()) {
        ok = false;
        break;
      }
      pushConst(instr.operands[0].asInt());
      break;

    case OpCode::PUSH_NULL:
      sim.push_back(Value::makeNull());
      break;

    case OpCode::DUP:
      if (sim.empty()) {
        ok = false;
        break;
      }
      sim.push_back(sim.back());
      break;

    case OpCode::POP:
      if (sim.empty()) {
        ok = false;
        break;
      }
      sim.pop_back();
      break;

    case OpCode::LOAD_GLOBAL: {
      if (instr.operands.empty() || !instr.operands[0].isStringValId()) {
        ok = false;
        break;
      }
      std::string name = chunk->getString(instr.operands[0].asStringValId());
      Value val = lookupGlobalByKey(name);
      if (val.isNull()) {
        ok = false;
        break;
      }
      sim.push_back(val);
      break;
    }

    case OpCode::CALL:
    case OpCode::TAIL_CALL: {
      if (instr.operands.empty() || !instr.operands[0].isInt()) {
        ok = false;
        break;
      }
      uint32_t n = instr.operands[0].asInt();
      if (sim.size() < n + 1) {
        ok = false;
        break;
      }
      std::vector<Value> args(n);
      for (uint32_t i = 0; i < n; ++i) {
        auto v = sim.back();
        sim.pop_back();
        if (!v) {
          ok = false;
          break;
        }
        args[n - 1 - i] = *v;
      }
      if (!ok)
        break;
      auto callee = sim.back();
      sim.pop_back();
      if (!callee || !callee->isHostFuncId()) {
        ok = false;
        break;
      }
      thunk.calls.push_back({callee->asHostFuncId(), std::move(args)});
      sim.push_back(std::nullopt); // return value not known
      break;
    }
    case OpCode::FFI_CALL: {
      if (instr.operands.size() != 3 || !instr.operands[0].isInt() || !instr.operands[1].isInt() ||
          !instr.operands[2].isInt()) {
        ok = false;
        break;
      }
      uint64_t ret_type_raw = instr.operands[0].asInt();
      uint64_t param_types_raw = instr.operands[1].asInt();
      uint32_t arg_count = instr.operands[2].asInt();

      if (sim.size() < arg_count + 4) {
        ok = false;
        break;
      }

      // Pop args
      std::vector<Value> args(arg_count);
      for (uint32_t i = 0; i < arg_count; ++i) {
        auto v = sim.back();
        sim.pop_back();
        if (!v) {
          ok = false;
          break;
        }
        args[arg_count - 1 - i] = *v;
      }
      if (!ok)
        break;

      // Pop fn_ptr
      auto fn_ptr_val = sim.back();
      sim.pop_back();
      if (!fn_ptr_val || !fn_ptr_val->isPtr()) {
        ok = false;
        break;
      }
      void *fn_ptr = fn_ptr_val->asPtr();

      // For now, just push null - this is a stub for callback thunk compilation
      // Full implementation would call havel_vm_ffi_call
      sim.push_back(Value::makeNull());
      break;
    }
    case OpCode::CALL_DYN: {
      if (sim.empty()) {
        ok = false;
        break;
      }
      auto nv = sim.back();
      sim.pop_back();
      if (!nv || !nv->isInt()) {
        ok = false;
        break;
      }
      uint32_t n = static_cast<uint32_t>(nv->asInt());
      if (sim.size() < n + 1) {
        ok = false;
        break;
      }
      std::vector<Value> args(n);
      for (uint32_t i = 0; i < n; ++i) {
        auto v = sim.back();
        sim.pop_back();
        if (!v) {
          ok = false;
          break;
        }
        args[n - 1 - i] = *v;
      }
      if (!ok)
        break;
      auto callee = sim.back();
      sim.pop_back();
      if (!callee || !callee->isHostFuncId()) {
        ok = false;
        break;
      }
      thunk.calls.push_back({callee->asHostFuncId(), std::move(args)});
      sim.push_back(std::nullopt);
      break;
    }
    case OpCode::CALL_SPREAD: {
      // Dynamic spread not supported in callback thunk compilation
      ok = false;
      break;
    }

    case OpCode::CALL_METHOD: {
      if (instr.operands.size() < 2 || !instr.operands[0].isStringValId() ||
          !instr.operands[1].isInt()) {
        ok = false;
        break;
      }
      std::string method = chunk->getString(instr.operands[0].asStringValId());
      uint32_t n = instr.operands[1].asInt();
      if (sim.size() < n + 1) {
        ok = false;
        break;
      }
      std::vector<Value> args(n);
      for (uint32_t i = 0; i < n; ++i) {
        auto v = sim.back();
        sim.pop_back();
        if (!v) {
          ok = false;
          break;
        }
        args[n - 1 - i] = *v;
      }
      if (!ok)
        break;
      auto recv = sim.back();
      sim.pop_back();
      if (!recv) {
        ok = false;
        break;
      }

      // Resolve method on receiver (mirrors VM::executeInstruction CALL_METHOD logic)
      uint32_t host_idx = 0;
      bool found_host = false;
      bool found_via_module = false;
      bool is_instance = false;
      Value vm_func = Value::makeNull();

      if (recv->isObjectId()) {
        auto *obj = heap_.object(recv->asObjectId());
        if (obj) {
          auto it = obj->find(method);
          if (it != obj->end()) {
            if (it->second.isHostFuncId()) {
              host_idx = it->second.asHostFuncId();
              found_host = true;
              // Parity with CALL_METHOD's direct-field arm
              // (VMControlFlow.cpp): a host-fn field that does not
              // want self never receives the receiver, regardless of
              // whether the receiver object is bound to a global.
              bool isClassProtoSim = obj->get("__class") != nullptr ||
                                     obj->get("__struct") != nullptr ||
                                     obj->get("__is_class") != nullptr;
              bool wantsSelfSim = host_function_wants_self_.count(it->second.asHostFuncId()) > 0;
              if (!isClassProtoSim && !wantsSelfSim) {
                found_via_module = true;
              }
            } else if (it->second.isFunctionObjId() || it->second.isClosureId()) {
              vm_func = it->second;
              is_instance = true;
            }
          }
        }
        // Check prototype chain
        if (!found_host && vm_func.isNull()) {
          auto *proto = heap_.object(recv->asObjectId());
          if (proto) {
            auto *cv = proto->get("__class");
            if (!cv)
              cv = proto->get("__struct");
            if (cv && cv->isObjectId())
              proto = heap_.object(cv->asObjectId());
            else
              proto = nullptr;
          }
          while (proto) {
            auto *mv = proto->get(method);
            if (mv) {
              if (mv->isHostFuncId()) {
                host_idx = mv->asHostFuncId();
                found_host = true;
                break;
              } else if (mv->isFunctionObjId() || mv->isClosureId()) {
                vm_func = *mv;
                break;
              }
            }
            auto *pv = proto->get("__parent");
            if (pv && pv->isObjectId())
              proto = heap_.object(pv->asObjectId());
            else
              break;
          }
        }
        // Check type prototypes
        if (!found_host && vm_func.isNull()) {
          std::string tn;
          if (recv->isStringValId() || recv->isStringId()) {
            tn = "string";
          } else if (recv->isInt()) {
            tn = "int";
          } else if (recv->isDouble()) {
            tn = "float";
          } else if (recv->isBool()) {
            tn = "bool";
          } else if (recv->isArrayId()) {
            tn = "array";
          } else if (recv->isObjectId()) {
            tn = "object";
          } else if (recv->isSetId()) {
            tn = "set";
          } else if (recv->isThreadId()) {
            tn = "thread";
          } else if (recv->isIntervalId()) {
            tn = "interval";
          } else if (recv->isTimeoutId()) {
            tn = "timeout";
          } else if (recv->isWaitGroupId()) {
            tn = "waitgroup";
          } else if (recv->isRangeId()) {
            tn = "range";
          } else if (recv->isChannelId()) {
            tn = "channel";
          } else if (recv->isHostFuncId()) {
            std::string receiver_name;
            if (recv->asHostFuncId() < host_function_names_.size()) {
              receiver_name = host_function_names_[recv->asHostFuncId()];
            }
            std::string dotted_name = receiver_name + "." + method;
            for (size_t i = 0; i < host_function_names_.size(); ++i) {
              if (host_function_names_[i] == dotted_name) {
                host_idx = static_cast<uint32_t>(i);
                found_host = true;
                found_via_module = true;
                break;
              }
            }
          }
          if (!tn.empty()) {
            auto pt = prototypes_.find(tn);
            if (pt != prototypes_.end()) {
              auto mt = pt->second.find(method);
              if (mt != pt->second.end()) {
                host_idx = mt->second;
                found_host = true;
              }
            }
          }
        }
      }

      if (!found_host) {
        ok = false;
        break;
      }

      // Assemble args using same convention as VM
      std::vector<Value> all_args;
      if (is_instance || found_via_module) {
        all_args = std::move(args);
      } else {
        all_args.reserve(n + 1);
        all_args.push_back(*recv);
        all_args.insert(all_args.end(), args.begin(), args.end());
      }
      thunk.calls.push_back({host_idx, std::move(all_args)});
      sim.push_back(std::nullopt);
      break;
    }

    case OpCode::RETURN:
      break;

    default:
      ok = false;
      break;
    }
  }

  if (!ok || thunk.calls.empty())
    return {};
  return thunk;
}
// ============================================================================
// Image helpers - GC-managed image creation
// ============================================================================

VMImage VM::createImage(int width, int height, int stride, PixelFormat format,
                        const uint8_t *data) {
  VMImage img;
  img.width = width;
  img.height = height;
  img.stride = stride;
  img.format = format;

  // Create GC-managed byte array for image data
  size_t dataSize = stride > 0 ? static_cast<size_t>(stride) * height : width * height * 4;
  auto arrayRef = createHostArray();
  for (size_t i = 0; i < dataSize; ++i) {
    pushHostArrayValue(arrayRef, static_cast<int64_t>(data[i]));
  }

  // Store array reference in VMImage
  img.object_ref = ObjectRef{arrayRef.id};

  return img;
}

VMImage VM::createImageFromRGBA(int width, int height, const std::vector<uint8_t> &rgbaData) {
  // RGBA format: 4 bytes per pixel
  int stride = width * 4;
  return createImage(width, height, stride, PixelFormat::RGBA8, rgbaData.data());
}

void VM::setEventQueue(class EventQueue *eq) {
  event_queue_ = eq;
  if (eq && !timer_handler_registered_) {
    timer_handler_registered_ = true;
    eq->onEvent(EventType::TIMER_FIRE, [this](const Event &event) {
      auto *payload = static_cast<TimerFirePayload *>(event.ptr);
      if (!payload)
        return;
      bool is_timeout = (event.data1 == 1);
      PendingTimerCallback pcb;
      pcb.closure = payload->closure;
      pcb.callback_id = payload->callback_id;
      pcb.timer_id = payload->timer_id;
      pcb.is_timeout = is_timeout;
      pcb.has_callback_id = payload->has_callback_id;
      pcb.in_flight = payload->in_flight;
      {
        std::lock_guard<std::mutex> lk(pending_timer_mutex_);
        pending_timer_callbacks_.push_back(pcb);
      }
      delete payload;
    });
    eq->onEvent(EventType::ASYNC_HOST_COMPLETE, [this](const Event &event) {
      auto *cell = static_cast<AsyncCxxResult *>(event.ptr);
      if (!cell)
        return;
      // move the cell out before handling: the event owns the
      // last reference once the handler returns
      AsyncCxxResult owned(std::move(*cell));
      delete cell;
      handleAsyncHostComplete(event.data1, owned);
    });
  }
}

void VM::executePendingTimerCallbacks() {
  std::vector<PendingTimerCallback> callbacks;
  {
    std::lock_guard<std::mutex> lk(pending_timer_mutex_);
    callbacks = std::move(pending_timer_callbacks_);
    pending_timer_callbacks_.clear();
  }
  if (callbacks.empty())
    return;
  for (auto &cb : callbacks) {
    if (exit_requested_.load())
      break;
    // Skip callbacks for intervals stopped after their TIMER_FIRE event
    // was queued: intervalStop() joins the pusher and releases the pin,
    // but queued events still fired — up to a whole backlog running
    // after the script's stop() returned (probe: 7/8/18 post-stop
    // bodies). The heap Interval survives until GC sweeps it;
    // isRunning() false = cancelled, the authoritative signal.
    if (!cb.is_timeout) {
      ::havel::Interval *interval = heap_.interval(cb.timer_id);
      if (!interval || !interval->isRunning()) {
        ::havel::debug("[VM] dropping TIMER_FIRE for stopped/removed "
                       "interval id={}",
                       cb.timer_id);
        continue;
      }
    } else {
      ::havel::Timeout *timeout = heap_.timeout(cb.timer_id);
      if (!timeout || timeout->isCancelled()) {
        ::havel::debug("[VM] dropping TIMER_FIRE for cancelled/removed "
                       "timeout id={}",
                       cb.timer_id);
        continue;
      }
    }
    try {
      // Per-callback work bound. When no total budget is configured
      // (max_instructions_ == 0, the production-daemon default), a timer
      // body could loop forever and wedge the whole pump — proven
      // 2026-12-03: an interval body with an infinite loop hung the
      // process (RC=124, no further output). Arm a default of 50M
      // instructions for the callback scope (matching hvtest's default),
      // restore the previous state after. When a limit IS configured
      // (hvtest), leave it alone — it already bounds the body.
      const uint64_t saved_max = max_instructions_;
      const bool budget_owner = (saved_max == 0);
      if (budget_owner) {
        setMaxInstructions(50000000ULL);
      }
      struct BudgetRestore {
        VM *vm;
        uint64_t mx;
        bool own;
        ~BudgetRestore() {
          if (own) {
            vm->setMaxInstructions(mx);
          }
        }
      } budget_restore{this, saved_max, budget_owner};
      Value result =
          cb.has_callback_id ? invokeCallback(cb.callback_id, {}) : callFunction(cb.closure, {});
      if (cb.is_timeout) {
        addTimeoutResult(cb.timer_id, result);
        // Release the pinned timeout closure after it fires.
        releaseTimeoutClosure(cb.timer_id);
      } else {
        addIntervalResult(cb.timer_id, result);
      }
    } catch (const std::exception &e) {
      ::havel::error("[VM] Timer callback exception: {}", e.what());
    }
    // The body has finished (or failed): release the interval's in-flight
    // flag so it can schedule its next fire. A body that throws still
    // counts as a completed fire - otherwise the interval would never
    // run again after its first failure.
    if (cb.in_flight) {
      cb.in_flight->store(false, std::memory_order_release);
    }
  }
}

void VM::handleAsyncHostComplete(uint32_t token, const AsyncCxxResult &cell) {
  // VM thread: a blocking host call finished on a worker. Run the lift
  // (builds the result Value from the C++ cell), then resume the parked
  // goroutine. Both lift captures and the record are VM-side state.
  PendingHostCall record;
  {
    std::lock_guard<std::mutex> lock(pending_host_calls_mutex_);
    auto it = pending_host_calls_.find(token);
    if (it == pending_host_calls_.end()) {
      ::havel::debug("[VM] async host complete: token {} unmatched (call "
                     "aborted) - dropped",
                     token);
      return;
    }
    record = std::move(it->second);
    pending_host_calls_.erase(it);
  }

  Value result = Value::makeNull();
  try {
    if (record.vm_lift)
      result = record.vm_lift(cell);
  } catch (const std::exception &e) {
    ::havel::error("[VM] async host lift threw: {}", e.what());
  } catch (...) {
    ::havel::error("[VM] async host lift threw unknown exception");
  }

  auto *sched = getScheduler();
  if (sched) {
    sched->resumeExternalWithValue(token, std::move(result));
  } else {
    ::havel::warn("[VM] async host complete with no scheduler - dropped");
  }
}

std::unique_ptr<BytecodeInterpreter> createVM() {
  return std::make_unique<VM>();
}

void VM::processPendingEvents() {
  if (timer_check_func_)
    timer_check_func_();
  if (event_queue_)
    event_queue_->processAll();
  // Drain fired timer/interval callbacks. TIMER_FIRE events land in
  // pending_timer_callbacks_ via setEventQueue's handler; without this
  // drain they are never executed and scripts relying on timeout{}
  // blocks (e.g. test_conditional.hv's 35s exit guard) hang forever.
  executePendingTimerCallbacks();
  // Drive scheduler sleep wakeups. Without this, a goroutine that suspends
  // via FIBER_SLEEP (which sets wait_handle.deadline) will never be promoted
  // back to Runnable while the MAIN script is blocking inside the chunked
  // sleep loop in VMHostFunctions.cpp's "sleep" host function. That loop
  // only calls processPendingEvents() between chunks; promoting here lets
  // the next yield_callback_/pickNext observe the woken goroutine.
  if (scheduler_) {
    scheduler_->wakeSleepingGoroutines();
  }
}

void VM::processEventsAndYield() {
  processPendingEvents();
  if (yield_callback_ && !isInlineYieldActive()) {
    yield_callback_();
  }
}

} // namespace havel::compiler
