#include "VM.hpp"
#include "VMInternals.hpp"
#include "../../../utils/Logger.hpp"
#include "../../utils/ErrorPrinter.hpp"

#include <set>
#include <sstream>

namespace havel::compiler {

void VM::registerHostFunction(const std::string &name, BytecodeHostFunction function) {
  // Stamp metadata before any early return: the two-argument overload takes
  // any argument count, so it clears a stale arity left by a previous
  // arity-checked registration of the same name.
  auto &meta = host_function_meta_[name];
  meta.arity.reset();
  if (!host_module_scope_.empty() && !meta.module_explicit)
    meta.module = host_module_scope_;

  auto it = host_functions.find(name);
  if (it != host_functions.end()) {
    // Duplicate registration: the winner is whichever registration runs
    // last. Log so duplicate impls cannot silently diverge (real example:
    // process.runDetached accepted arrays via the bridge copy but only
    // strings via the stdlib copy until they were unified).
    havel::debug("duplicate host function registration for '" + name +
                 "' - overwriting previous implementation");
    auto rootIt = host_function_gc_roots_.find(name);
    if (rootIt != host_function_gc_roots_.end()) {
      unpinExternalRoot(rootIt->second);
      host_function_gc_roots_.erase(rootIt);
    }
  }
  host_functions[name] = std::move(function);
  uint32_t idx = getHostFunctionIndex(name);
  host_function_globals_[name] = Value::makeHostFuncId(idx);
}

void VM::registerHostFunction(const std::string &name, size_t arity,
                              BytecodeHostFunction function) {
  registerHostFunction(
      name, [arity, function = std::move(function), name](const std::vector<Value> &args) -> Value {
        if (args.size() != arity) {
          COMPILER_THROW("Host function '" + name + "' expects " + std::to_string(arity) +
                         " arguments, got " + std::to_string(args.size()));
        }
        return function(args);
      });
  // The two-argument overload above clears arity, since it accepts any
  // argument count; record the checked arity after it has stamped the module.
  host_function_meta_[name].arity = arity;
}

void VM::unregisterHostFunction(const std::string &name) {
  auto global = host_function_globals_.find(name);
  if (global == host_function_globals_.end()) {
    return;
  }

  const uint32_t index = global->second.asHostFuncId();
  host_functions.erase(name);
  host_function_meta_.erase(name);
  // RobinHoodHashMap has no erase-by-iterator overload - erase by key.
  // (erase(global) tried to convert the iterator to const std::string
  // and failed to compile, blocking every build.)
  host_function_globals_.erase(global->first);
  host_function_wants_self_.erase(index);
  if (auto root = host_function_gc_roots_.find(name);
      root != host_function_gc_roots_.end()) {
    unpinExternalRoot(root->second);
    host_function_gc_roots_.erase(root);
  }
}

std::vector<HostFunctionInfo> VM::getHostFunctionInfo() const {
  std::vector<HostFunctionInfo> rows;
  rows.reserve(host_function_names_.size());
  for (uint32_t i = 0; i < host_function_names_.size(); ++i) {
    const std::string &name = host_function_names_[i];

    HostFunctionInfo info;
    info.name = name;
    info.index = i;

    if (auto meta = host_function_meta_.find(name); meta != host_function_meta_.end()) {
      info.arity = meta->second.arity;
      info.module = meta->second.module;
    }

    // Same rule buildNamespaceGlobals uses to group dotted names, so the
    // debugger and the VM agree on what a namespace prefix is.
    auto dot = name.find('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < name.size())
      info.namespace_prefix = name.substr(0, dot);

    auto fn = host_functions.find(name);
    info.callable = fn != host_functions.end() && static_cast<bool>(fn->second);
    info.bound_as_global = host_function_globals_.find(name) != host_function_globals_.end();

    rows.push_back(std::move(info));
  }
  return rows;
}

std::optional<HostFunctionInfo> VM::getHostFunctionInfoByName(const std::string &name) const {
  for (auto &row : getHostFunctionInfo())
    if (row.name == name)
      return row;
  return std::nullopt;
}

bool VM::hasHostFunction(const std::string &name) const {
  return host_functions.find(name) != host_functions.end();
}

uint32_t VM::getHostFunctionIndex(const std::string &name) {
  // Find existing index
  for (uint32_t i = 0; i < host_function_names_.size(); i++) {
    if (host_function_names_[i] == name) {
      return i;
    }
  }
  // Register if not found (shouldn't happen for registered functions)
  uint32_t idx = static_cast<uint32_t>(host_function_names_.size());
  host_function_names_.push_back(name);
  return idx;
}

ObjectRef VM::createHostObject() {
  return heap_.allocateObject();
}

ArrayRef VM::createHostArray() {
  return heap_.allocateArray();
}

StringRef VM::createRuntimeString(std::string value) {
  return heap_.allocateString(std::move(value));
}

size_t VM::getRuntimeStringLength(StringRef string_ref) {
  auto *str = heap_.string(string_ref.id);
  return str ? str->length() : 0;
}

uint32_t VM::getStringId(const Value &str) {
  if (str.isStringId()) {
    return str.asStringId();
  }
  return 0;
}

void VM::setHostObjectField(ObjectRef object_ref, const std::string &key, Value value) {
  auto *object = heap_.object(object_ref.id);
  if (!object) {
    COMPILER_THROW("setHostObjectField unknown object id");
  }
  if (key != "__frozen__" && key != "__sealed__") {
    auto it = object->find("__frozen__");
    if (it != object->end() && it->second.isBool() && it->second.asBool())
      COMPILER_THROW("cannot set field on frozen object");
  }
  // ObjectEntry::set (not operator[]) so shape_version bumps: the JIT
  // OBJECT_GET inline cache keys on (obj_id, shape_version, key). The
  // raw operator[] path skipped the bump, so a write through this seam
  // (havel_vm_object_set_raw -> setHostObjectField, e.g. scope.upcount
  // from JIT-compiled scopeResolveUpvalue) left the IC serving the
  // PRE-write value: the compiled parent-scope walk read a stale null
  // for scope.parent, resolved nothing, and every capture came back -1.
  object->set(key, std::move(value));
}

void VM::pushHostArrayValue(ArrayRef array_ref, Value value) {
  auto *array = heap_.array(array_ref.id);
  if (!array) {
    COMPILER_THROW("pushHostArrayValue unknown array id");
  }
  array->push_back(std::move(value));
  heap_.bumpArrayVersion(array_ref.id);
}

// Array helpers
size_t VM::getHostArrayLength(ArrayRef array_ref) {
  auto *array = heap_.array(array_ref.id);
  if (!array)
    return 0;
  return array->size();
}

Value VM::execLengthOp(Value v) {
  if (v.isObjectId()) {
    Value opMethod = getHostObjectField(ObjectRef{v.asObjectId(), true}, "op_length");
    if (!opMethod.isNull() &&
        (opMethod.isFunctionObjId() || opMethod.isClosureId() || opMethod.isHostFuncId())) {
      return callFunction(opMethod, {v});
    }
    // Try object.len prototype
    auto typeIt = prototypes_.find("object");
    if (typeIt != prototypes_.end()) {
      auto methodIt = typeIt->second.find("len");
      if (methodIt != typeIt->second.end()) {
        auto fnIt = host_functions.find(host_function_names_[methodIt->second]);
        if (fnIt != host_functions.end())
          return fnIt->second({v});
      }
    }
    // No op_length method and no object.len prototype: nothing to call.
    COMPILER_THROW("Length operator requires array, string, object, or set");
  }
  if (v.isArrayId()) {
    return Value::makeInt(static_cast<int64_t>(getHostArrayLength(ArrayRef{v.asArrayId()})));
  } else if (v.isStringValId()) {
    if (current_chunk) {
      return Value::makeInt(
          static_cast<int64_t>(current_chunk->getString(v.asStringValId()).size()));
    }
    return Value::makeInt(0);
  } else if (v.isStringId()) {
    auto *s = heap_.string(v.asStringId());
    return Value::makeInt(s ? static_cast<int64_t>(s->size()) : 0);
  } else if (v.isSetId()) {
    // Try set.len prototype
    auto typeIt = prototypes_.find("set");
    if (typeIt != prototypes_.end()) {
      auto methodIt = typeIt->second.find("len");
      if (methodIt != typeIt->second.end()) {
        auto fnIt = host_functions.find(host_function_names_[methodIt->second]);
        if (fnIt != host_functions.end())
          return fnIt->second({v});
      }
    }
  } else if (v.isRangeId()) {
    auto *r = heap_.range(v.asRangeId());
    if (!r)
      return Value::makeInt(0);
    if (r->step == 0)
      return Value::makeInt(0);
    int64_t delta = r->end - r->start;
    int64_t step = r->step;
    int64_t count = 0;
    if ((step > 0 && delta >= 0) || (step < 0 && delta <= 0)) {
      int64_t span = step > 0 ? delta : -delta;
      int64_t absStep = step > 0 ? step : -step;
      count = span / absStep + 1;
    }
    if (count < 0)
      count = 0;
    return Value::makeInt(count);
  }
  // No branch matched: log the tag so a bad encoding cannot fail silently,
  // then throw.
  uint64_t tag = v.getTagBits() & 0x7;
  havel::debug("len operator: unhandled value tag=" + std::to_string(tag) +
               " isArray=" + std::to_string(static_cast<int>(v.isArrayId())) +
               " isString=" + std::to_string(static_cast<int>(v.isStringId())) +
               " isObject=" + std::to_string(static_cast<int>(v.isObjectId())) +
               " isSet=" + std::to_string(static_cast<int>(v.isSetId())) +
               " isRange=" + std::to_string(static_cast<int>(v.isRangeId())) +
               " isIter=" + std::to_string(static_cast<int>(v.isIteratorId())));
  COMPILER_THROW("Length operator requires array, string, object, or set");
}

Value VM::getHostArrayValue(ArrayRef array_ref, size_t index) {
  auto *array = heap_.array(array_ref.id);
  if (!array || index >= array->size())
    return Value::makeNull();
  return (*array)[index];
}

void VM::setHostArrayValue(ArrayRef array_ref, size_t index, Value value) {
  auto *array = heap_.array(array_ref.id);
  if (!array)
    return;
  if (index >= array->size()) {
    // Extend array if needed
    while (array->size() <= index) {
      array->push_back(Value::makeNull());
    }
  }
  (*array)[index] = std::move(value);
  heap_.bumpArrayVersion(array_ref.id);
}

Value VM::popHostArrayValue(ArrayRef array_ref) {
  auto *array = heap_.array(array_ref.id);
  if (!array || array->empty())
    return Value::makeNull();
  auto value = std::move(array->back());
  array->pop_back();
  heap_.bumpArrayVersion(array_ref.id);
  return value;
}

void VM::insertHostArrayValue(ArrayRef array_ref, size_t index, Value value) {
  auto *array = heap_.array(array_ref.id);
  if (!array)
    return;
  if (index > array->size())
    index = array->size();
  array->insert(array->begin() + index, std::move(value));
  heap_.bumpArrayVersion(array_ref.id);
}

Value VM::removeHostArrayValue(ArrayRef array_ref, size_t index) {
  auto *array = heap_.array(array_ref.id);
  if (!array || index >= array->size())
    return Value::makeNull();
  auto value = std::move((*array)[index]);
  array->erase(array->begin() + index);
  heap_.bumpArrayVersion(array_ref.id);
  return value;
}

// Range helpers
bool VM::isInRange(RangeRef range_ref, int64_t value) {
  auto *r = heap_.range(range_ref.id);
  if (!r)
    return false;

  if (r->step > 0) {
    return value >= r->start && value < r->end && (value - r->start) % r->step == 0;
  } else {
    return value <= r->start && value > r->end && (r->start - value) % (-r->step) == 0;
  }
}

// Enum helpers
uint32_t VM::registerEnumType(const std::string &name, const std::vector<std::string> &variants) {
  return heap_.registerEnumType(name, variants);
}

EnumRef VM::createEnum(uint32_t typeId, uint32_t tag, size_t payloadCount) {
  return heap_.allocateEnum(typeId, tag, payloadCount);
}

uint32_t VM::getEnumTag(EnumRef enum_ref) {
  return heap_.enumTag(enum_ref.id);
}

Value VM::getEnumPayload(EnumRef enum_ref, size_t index) {
  auto it = heap_.enums_.find(enum_ref.id);
  if (it == heap_.enums_.end() || index >= it->second.second.size()) {
    return Value::makeNull();
  }
  return it->second.second[index];
}

void VM::setEnumPayload(EnumRef enum_ref, size_t index, const Value &value) {
  auto it = heap_.enums_.find(enum_ref.id);
  if (it == heap_.enums_.end() || index >= it->second.second.size()) {
    return;
  }
  it->second.second[index] = value;
}

uint32_t VM::getEnumPayloadCount(EnumRef enum_ref) {
  auto it = heap_.enums_.find(enum_ref.id);
  if (it == heap_.enums_.end())
    return 0;
  return static_cast<uint32_t>(it->second.second.size());
}

std::string VM::getEnumTypeName(uint32_t typeId) const {
  if (typeId >= heap_.enumTypes_.size())
    return "";
  return heap_.enumTypes_[typeId].name;
}

std::string VM::getEnumVariantName(uint32_t typeId, uint32_t tag) const {
  if (typeId >= heap_.enumTypes_.size())
    return "";
  const auto &variants = heap_.enumTypes_[typeId].variantNames;
  if (tag >= variants.size())
    return "";
  return variants[tag];
}

uint32_t VM::getEnumTypeVariantCount(uint32_t typeId) const {
  if (typeId >= heap_.enumTypes_.size())
    return 0;
  return static_cast<uint32_t>(heap_.enumTypes_[typeId].variantNames.size());
}

// Membership helpers
bool VM::arrayContains(ArrayRef array_ref, const Value &value) {
  auto *array = heap_.array(array_ref.id);
  if (!array)
    return false;
  for (const auto &item : *array) {
    if (valuesEqual(item, value)) {
      return true;
    }
  }
  return false;
}

bool VM::objectHasKey(ObjectRef object_ref, const std::string &key) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return false;
  return object->find(key) != object->end();
}

// Iterator helpers
IteratorRef VM::createIterator(const Value &iterable) {
  IteratorRef ref;

  // _G globals mirror: iterate the live globals maps, not the stale heap snapshot
  if (iterable.isObjectId() && iterable.asObjectId() == globals_mirror_object_id_) {
    ref.id = heap_.createIterator(iterable);
    auto *iter = heap_.iterator(ref.id);
    if (iter) {
      iter->keys.clear();
      std::set<std::string> seen;
      for (const auto &[name, _] : globals) {
        if (seen.insert(name).second)
          iter->keys.push_back(name);
      }
      for (const auto &[name, _] : host_function_globals_) {
        if (seen.insert(name).second)
          iter->keys.push_back(name);
      }
    }
    return ref;
  }

  // Materialize StringValId to heap StringId so iterator can resolve characters
  Value effective = iterable;
  if (iterable.isStringValId()) {
    if (current_chunk) {
      const std::string &src = current_chunk->getString(iterable.asStringValId());
      auto strRef = heap_.allocateString(src);
      effective = Value::makeStringId(strRef.id);
    }
  }

  ref.id = heap_.createIterator(effective);
  return ref;
}

Value VM::iteratorNext(IteratorRef iterRef) {
  auto *iter = heap_.iterator(iterRef.id);
  if (!iter) {
    return heap_.iteratorNext(iterRef.id);
  }

  // _G globals mirror: resolve values from the live globals maps
  if (iter->iterable.isObjectId() && iter->iterable.asObjectId() == globals_mirror_object_id_) {
    if (iter->index >= iter->keys.size()) {
      auto resultObj = heap_.allocateObject();
      auto *obj = heap_.object(resultObj.id);
      (*obj)["first"] = Value::makeNull();
      (*obj)["second"] = Value::makeNull();
      (*obj)["done"] = Value::makeBool(true);
      return Value::makeObjectId(resultObj.id);
    }
    auto key = iter->keys[iter->index++];
    auto keyStrRef = heap_.allocateString(key);
    Value first = Value::makeStringId(keyStrRef.id);
    Value second = Value::makeNull();
    auto it = globals.find(key);
    if (it != globals.end()) {
      second = it->second;
    } else {
      auto hostIt = host_function_globals_.find(key);
      if (hostIt != host_function_globals_.end()) {
        second = hostIt->second;
      }
    }
    auto resultObj = heap_.allocateObject();
    auto *obj = heap_.object(resultObj.id);
    (*obj)["first"] = first;
    (*obj)["second"] = second;
    (*obj)["done"] = Value::makeBool(false);
    return Value::makeObjectId(resultObj.id);
  }

  return heap_.iteratorNext(iterRef.id);
}

// Object helpers
std::vector<std::string> VM::getHostObjectKeys(ObjectRef object_ref) {
  if (object_ref.id == globals_mirror_object_id_) {
    std::vector<std::string> keys;
    for (const auto &pair : globals) {
      keys.push_back(pair.first);
    }
    return keys;
  }
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return {};
  // getKeys() honours the object's ordering contract: a sorted object
  // reports its keys in sorted order, an unsorted one (`!{}`) in insertion
  // order. Iterating the raw unordered_map here reported hash order for
  // BOTH, so `!{}` objects silently lost their insertion order.
  return object->getKeys();
}

std::vector<std::pair<std::string, Value>> VM::getHostObjectEntries(ObjectRef object_ref) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return {};
  return std::vector<std::pair<std::string, Value>>(object->begin(), object->end());
}

bool VM::hasHostObjectField(ObjectRef object_ref, const std::string &key) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return false;
  return object->find(key) != object->end();
}

Value VM::getHostObjectField(ObjectRef object_ref, const std::string &key) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return Value::makeNull();

  auto it = object->find(key);
  if (it != object->end())
    return it->second;

  // Check prototype chain via __proto__, __class, or __struct
  for (const char *protoKey : {"__proto__", "__class", "__struct"}) {
    auto protoIt = object->find(protoKey);
    if (protoIt != object->end() && protoIt->second.isObjectId()) {
      return getHostObjectField(ObjectRef{protoIt->second.asObjectId(), true}, key);
    }
  }

  return Value::makeNull();
}

bool VM::deleteHostObjectField(ObjectRef object_ref, const std::string &key) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return false;
  if (key == "__frozen__" || key == "__sealed__")
    return false;
  {
    auto it = object->find("__frozen__");
    if (it != object->end() && it->second.isBool() && it->second.asBool())
      return false;
  }
  {
    auto it = object->find("__sealed__");
    if (it != object->end() && it->second.isBool() && it->second.asBool()) {
      if (object->find(key) != object->end())
        return false;
    }
  }
  return object->erase(key) > 0;
}

void VM::setHostObjectFrozen(ObjectRef object_ref, bool frozen) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return;
  if (frozen) {
    (*object)["__frozen__"] = Value::makeBool(true);
    (*object)["__sealed__"] = Value::makeBool(true);
  } else {
    object->erase("__frozen__");
    object->erase("__sealed__");
  }
}

void VM::setHostObjectSealed(ObjectRef object_ref, bool sealed) {
  auto *object = heap_.object(object_ref.id);
  if (!object)
    return;
  if (sealed) {
    (*object)["__sealed__"] = Value::makeBool(true);
  } else {
    object->erase("__sealed__");
  }
}

// Function calling
Value VM::callHostFunction(const Value &fn, const std::vector<Value> &args) {
  if (fn.isHostFuncId()) {
    uint32_t host_func_idx = fn.asHostFuncId();
    if (host_func_idx >= host_function_names_.size()) {
      COMPILER_THROW("Host function index out of range: " + std::to_string(host_func_idx));
    }
    const std::string &name = host_function_names_[host_func_idx];
    auto it = host_functions.find(name);
    if (it == host_functions.end()) {
      COMPILER_THROW("Host function not found: " + name);
    }
    return it->second(args);
  }
  return Value::makeNull();
}

// General function call (handles both VM closures and host functions)
Value VM::callFunction(const Value &fn, const std::vector<Value> &args) {
  // Host function - direct call. The fast-tick budget is disarmed for the
  // duration: host functions execute synchronously for a C++ caller (JIT
  // bridges, timers, native re-entries), and the interpreter-only budget
  // cutoff protocol (module wrappers unwind with a null placeholder and a
  // live frame that only an interpreted CALL site can resume) cannot be
  // honored from C++. Without the disarm, a JIT-compiled caller received
  // the cutoff placeholder as a genuine null return - the tiered
  // self-hosted parse miscompiled on exactly this ("Unexpected token
  // Identifier" from a null Identifier node). See FastTickDisarmGuard.
  FastTickDisarmGuard tick_disarm(this);
  if (fn.isHostFuncId()) {
    return callHostFunction(fn, args);
  }

  // VM Closure or FunctionObject - use synchronous call with state isolation
  return callFunctionSync(fn, args);
}

// Call a method on a receiver
// This is the canonical method call used by both VM and JIT
Value VM::callMethod(Value receiver, uint32_t method_name_id, const std::vector<Value> &args) {
  if (!current_chunk)
    return Value::makeNull();

  // Push receiver and args onto stack
  pushStack(receiver);
  for (const auto &arg : args) {
    pushStack(arg);
  }

  // Create a synthetic instruction for CALL_METHOD
  Instruction instr;
  instr.opcode = OpCode::CALL_METHOD;

  // Use the existing string val ID directly - no need to add a new string
  uint32_t strIdx = method_name_id;

  // Operands: [method_name string val id, arg_count int]
  instr.operands = {Value::makeStringValId(strIdx), Value::makeInt(args.size())};

  // Execute via the main dispatch
  executeInstruction(instr);

  // Return the result from stack
  if (!stack.empty()) {
    return popStack();
  }
  return Value::makeNull();
}

// Call super method
Value VM::callSuper(Value receiver, uint32_t method_id, const std::vector<Value> &args) {
  if (!current_chunk)
    return Value::makeNull();

  // Push receiver and args
  pushStack(receiver);
  for (const auto &arg : args) {
    pushStack(arg);
  }

  // Create synthetic CALL_SUPER instruction
  Instruction instr;
  instr.opcode = OpCode::CALL_SUPER;

  // Use the existing string val ID directly
  uint32_t strIdx = method_id;

  instr.operands = {Value::makeStringValId(strIdx), Value::makeInt(args.size())};

  executeInstruction(instr);

  if (!stack.empty()) {
    return popStack();
  }
  return Value::makeNull();
}

// Prototype system - methods on types
void VM::registerPrototypeMethod(const std::string &typeName, const std::string &methodName,
                                 uint32_t hostFuncIndex) {
  prototypes_[typeName][methodName] = hostFuncIndex;
}

void VM::registerPrototypeMethodByName(const std::string &typeName, const std::string &methodName,
                                       const std::string &funcName) {
  // Find the function index by name
  for (size_t i = 0; i < host_function_names_.size(); ++i) {
    if (host_function_names_[i] == funcName) {
      prototypes_[typeName][methodName] = static_cast<uint32_t>(i);
      return;
    }
  }
  // Not found - register with 0 (will be null)
  prototypes_[typeName][methodName] = 0;
}

Value VM::getPrototypeMethodValue(const Value &value, const std::string &methodName) {
  std::string typeName;
  if (value.isStringValId() || value.isStringId() || value.isRegexValId()) {
    typeName = "string";
  } else if (value.isArrayId()) {
    typeName = "array";
  } else if (value.isObjectId()) {
    typeName = "object";

    // Check if the object has a __class with a custom class name
    auto *obj = heap_.object(value.asObjectId());
    if (obj) {
      auto *classVal = obj->get("__class");
      if (classVal) {
        if (classVal->isStringValId() || classVal->isStringId()) {
          uint32_t strIdx =
              classVal->isStringValId() ? classVal->asStringValId() : classVal->asStringId();
          auto *classStr = heap_.string(strIdx);
          if (classStr) {
            auto classIt = prototypes_.find(*classStr);
            if (classIt != prototypes_.end()) {
              auto methodIt = classIt->second.find(methodName);
              if (methodIt != classIt->second.end())
                return Value::makeHostFuncId(methodIt->second);
            }
            std::string lower = *classStr;
            for (auto &c : lower)
              if (c >= 'A' && c <= 'Z')
                c += 32;
            auto lowerIt = prototypes_.find(lower);
            if (lowerIt != prototypes_.end()) {
              auto methodIt = lowerIt->second.find(methodName);
              if (methodIt != lowerIt->second.end())
                return Value::makeHostFuncId(methodIt->second);
            }
            auto globalIt = globals.find(*classStr);
            if (globalIt != globals.end() && globalIt->second.isObjectId()) {
              auto *classObj = heap_.object(globalIt->second.asObjectId());
              if (classObj) {
                auto *fnVal = classObj->get(methodName);
                if (fnVal && fnVal->isHostFuncId()) {
                  uint32_t idx = fnVal->asHostFuncId();
                  if (classIt == prototypes_.end()) {
                    prototypes_[*classStr][methodName] = idx;
                  } else {
                    classIt->second[methodName] = idx;
                  }
                  return Value::makeHostFuncId(idx);
                }
              }
            }
          }
        } else if (classVal->isObjectId()) {
          auto *classObj = heap_.object(classVal->asObjectId());
          if (classObj) {
            auto *fnVal = classObj->get(methodName);
            if (fnVal && fnVal->isHostFuncId()) {
              return Value::makeHostFuncId(fnVal->asHostFuncId());
            }
          }
        }
      }
    }
  } else if (value.isSetId()) {
    typeName = "set";
  } else if (value.isInt()) {
    typeName = "int";
  } else if (value.isDouble()) {
    typeName = "float";
  } else if (value.isBool()) {
    typeName = "bool";
  } else if (value.isThreadId()) {
    typeName = "thread";
  } else if (value.isIntervalId()) {
    typeName = "interval";
  } else if (value.isTimeoutId()) {
    typeName = "timeout";
  } else if (value.isWaitGroupId()) {
    typeName = "waitgroup";
  } else if (value.isChannelId()) {
    typeName = "channel";
  } else if (value.isRangeId()) {
    typeName = "range";
  } else {
    return Value::makeNull();
  }

  auto typeIt = prototypes_.find(typeName);
  if (typeIt != prototypes_.end()) {
    auto methodIt = typeIt->second.find(methodName);
    if (methodIt != typeIt->second.end())
      return Value::makeHostFuncId(methodIt->second);
  }

  // Module object monkey-patch, mirroring interpreter CALL_METHOD step 1.5
  // (VMControlFlow.cpp:749-775): both lowercase and capitalized module
  // globals are checked, and patched closures/functions are returned as-is
  // (getPrototypeMethod collapses those to a host-index 0 sentinel, which
  // made JIT-compiled calls either miss the capital module object or invoke
  // an unrelated host function).
  std::string capName = typeName;
  if (!capName.empty() && capName[0] >= 'a' && capName[0] <= 'z')
    capName[0] = static_cast<char>(capName[0] - 32);
  for (const auto &modName : {typeName, capName}) {
    auto modIt = globals.find(modName);
    if (modIt != globals.end() && modIt->second.isObjectId()) {
      auto *modObj = heap_.object(modIt->second.asObjectId());
      if (modObj) {
        auto *val = modObj->get(methodName);
        if (val) {
          if (val->isHostFuncId()) {
            uint32_t idx = val->asHostFuncId();
            auto cacheIt = prototypes_.find(typeName);
            if (cacheIt == prototypes_.end()) {
              prototypes_[typeName][methodName] = idx;
            } else {
              cacheIt->second[methodName] = idx;
            }
            return Value::makeHostFuncId(idx);
          }
          if (val->isClosureId() || val->isFunctionObjId()) {
            return *val;
          }
        }
      }
    }
  }

  return Value::makeNull();
}

std::optional<uint32_t> VM::getPrototypeMethod(const Value &value, const std::string &methodName) {
  // Determine type name (try both lowercase and capitalized)
  std::string typeName;
  std::string moduleName;
  if (value.isStringValId() || value.isStringId() || value.isRegexValId()) {
    typeName = "string";
    moduleName = "string";
  } else if (value.isArrayId()) {
    typeName = "array";
    moduleName = "array";
  } else if (value.isObjectId()) {
    typeName = "object";
    moduleName = "Object"; // Object module uses capital O

    // Check if the object has a __class with a custom class name
    // This enables prototype method dispatch for host objects like Hotkey
    auto *obj = heap_.object(value.asObjectId());
    if (obj) {
      auto *classVal = obj->get("__class");
      if (classVal) {
        if (classVal->isStringValId() || classVal->isStringId()) {
          uint32_t strIdx =
              classVal->isStringValId() ? classVal->asStringValId() : classVal->asStringId();
          auto *classStr = heap_.string(strIdx);
          if (classStr) {
            // Use the class name for prototype lookup
            auto classIt = prototypes_.find(*classStr);
            if (classIt != prototypes_.end()) {
              auto methodIt = classIt->second.find(methodName);
              if (methodIt != classIt->second.end())
                return methodIt->second;
            }
            // Also try lowercase
            std::string lower = *classStr;
            for (auto &c : lower)
              if (c >= 'A' && c <= 'Z')
                c += 32;
            auto lowerIt = prototypes_.find(lower);
            if (lowerIt != prototypes_.end()) {
              auto methodIt = lowerIt->second.find(methodName);
              if (methodIt != lowerIt->second.end())
                return methodIt->second;
            }
            // Fallback: check globals for a global with the class name
            auto globalIt = globals.find(*classStr);
            if (globalIt != globals.end() && globalIt->second.isObjectId()) {
              auto *classObj = heap_.object(globalIt->second.asObjectId());
              if (classObj) {
                auto *fnVal = classObj->get(methodName);
                if (fnVal && fnVal->isHostFuncId()) {
                  uint32_t idx = fnVal->asHostFuncId();
                  if (classIt == prototypes_.end()) {
                    prototypes_[*classStr][methodName] = idx;
                  } else {
                    classIt->second[methodName] = idx;
                  }
                  return idx;
                }
              }
            }
          }
        } else if (classVal->isObjectId()) {
          // __class is an object - walk it for methods
          auto *classObj = heap_.object(classVal->asObjectId());
          if (classObj) {
            auto *fnVal = classObj->get(methodName);
            if (fnVal && fnVal->isHostFuncId()) {
              return fnVal->asHostFuncId();
            }
          }
        }
      }
    }
  } else if (value.isSetId()) {
    typeName = "set";
    moduleName = "set";
  } else if (value.isInt()) {
    typeName = "int";
    moduleName = "int";
  } else if (value.isDouble()) {
    typeName = "float";
    moduleName = "float";
  } else if (value.isBool()) {
    typeName = "bool";
    moduleName = "bool";
  } else if (value.isThreadId()) {
    typeName = "thread";
    moduleName = "thread";
  } else if (value.isIntervalId()) {
    typeName = "interval";
    moduleName = "interval";
  } else if (value.isTimeoutId()) {
    typeName = "timeout";
    moduleName = "timeout";
  } else if (value.isWaitGroupId()) {
    typeName = "waitgroup";
    moduleName = "waitgroup";
  } else if (value.isChannelId()) {
    typeName = "channel";
    moduleName = "channel";
  } else if (value.isRangeId()) {
    typeName = "range";
    moduleName = "range";
  } else {
    return std::nullopt;
  }

  // Look up method in prototype table (primary type, e.g. "object")
  auto typeIt = prototypes_.find(typeName);
  if (typeIt != prototypes_.end()) {
    auto methodIt = typeIt->second.find(methodName);
    if (methodIt != typeIt->second.end())
      return methodIt->second;
  }

  // Check if module object has this method (monkey-patching support)
  // Try both lowercase and capitalized module names
  for (const auto &modName : {moduleName, typeName}) {
    auto modIt = globals.find(modName);
    if (modIt != globals.end() && modIt->second.isObjectId()) {
      auto *modObj = heap_.object(modIt->second.asObjectId());
      if (modObj) {
        auto *val = modObj->get(methodName);
        if (val) {
          // If it's a host function, use it directly
          if (val->isHostFuncId()) {
            uint32_t idx = val->asHostFuncId();
            // Cache it in prototypes_ for faster future lookups
            if (typeIt == prototypes_.end()) {
              prototypes_[typeName][methodName] = idx;
            } else {
              typeIt->second[methodName] = idx;
            }
            return idx;
          }
          // If it's a closure or function object, we need to handle it differently
          // For now, store it as a special entry in prototypes_
          if (val->isClosureId() || val->isFunctionObjId()) {
            // Return a special index to indicate we need to call it differently
            // For now, just return the existing prototype index (will be handled by CALL_METHOD)
            return 0;
          }
        }
      }
    }
  }

  return std::nullopt;
}

std::vector<std::string> VM::getPrototypeMethods(const Value &value) {
  std::string typeName;
  if (value.isStringValId() || value.isRegexValId()) {
    typeName = "String";
  } else if (value.isArrayId()) {
    typeName = "Array";
  } else if (value.isObjectId()) {
    typeName = "Object";
  } else {
    return {};
  }

  auto typeIt = prototypes_.find(typeName);
  if (typeIt == prototypes_.end())
    return {};

  std::vector<std::string> methods;
  for (const auto &[name, fn] : typeIt->second) {
    methods.push_back(name);
  }
  return methods;
}

void VM::registerProtocol(const std::string &protocolName,
                          const std::unordered_set<std::string> &methods) {
  protocol_contracts_[protocolName] = methods;
}

void VM::registerProtocolImpl(const std::string &protocolName, const std::string &typeName) {
  protocol_impls_[protocolName].insert(typeName);
  type_protocols_[typeName].insert(protocolName);
}

bool VM::typeImplementsProtocol(const std::string &typeName,
                                const std::string &protocolName) const {
  auto it = type_protocols_.find(typeName);
  if (it == type_protocols_.end())
    return false;
  return it->second.count(protocolName) > 0;
}

std::unordered_set<std::string> VM::getTypeProtocols(const std::string &typeName) const {
  auto it = type_protocols_.find(typeName);
  if (it == type_protocols_.end())
    return {};
  return it->second;
}

std::unordered_set<std::string> VM::getProtocolMethods(const std::string &protocolName) const {
  auto it = protocol_contracts_.find(protocolName);
  if (it == protocol_contracts_.end())
    return {};
  return it->second;
}

std::vector<std::string> VM::getProtocolNames() const {
  std::vector<std::string> names;
  names.reserve(protocol_contracts_.size());
  for (const auto &[name, _] : protocol_contracts_) {
    names.push_back(name);
  }
  return names;
}

std::string VM::getTypeName(const Value &value) const {
  // Handle non-object (builtin) types first
  if (value.isNull())
    return "null";
  if (value.isBool())
    return "bool";
  if (value.isInt())
    return "int";
  if (value.isDouble())
    return "float";
  if (value.isStringValId() || value.isStringId() || value.isRegexValId())
    return "str";
  if (value.isArrayId())
    return "array";
  if (value.isSetId())
    return "set";
  if (value.isRangeId())
    return "range";
  if (value.isHostFuncId())
    return "hostfunc";
  if (value.isClosureId())
    return "closure";
  if (value.isFunctionObjId())
    return "fn";
  if (value.isEnumId())
    return "enum";
  if (value.isIteratorId())
    return "iterator";
  if (value.isBoundMethodId())
    return "boundmethod";
  if (value.isCoroutineId())
    return "coroutine";
  if (!value.isObjectId())
    return "";

  const auto *obj = heap_.object(value.asObjectId());
  if (!obj)
    return "";
  // Check __name on the object itself (struct/class prototypes store __name)
  auto nameIt = obj->data.find("__name");
  if (nameIt != obj->data.end() && nameIt->second.isStringValId() && current_chunk) {
    return current_chunk->getString(nameIt->second.asStringValId());
  }
  // Walk __class/__struct prototype chain for __name
  for (const char *protoKey : {"__class", "__struct"}) {
    auto protoIt = obj->data.find(protoKey);
    if (protoIt != obj->data.end() && protoIt->second.isObjectId()) {
      const auto *proto = heap_.object(protoIt->second.asObjectId());
      if (proto) {
        auto pnIt = proto->data.find("__name");
        if (pnIt != proto->data.end() && pnIt->second.isStringValId() && current_chunk) {
          return current_chunk->getString(pnIt->second.asStringValId());
        }
      }
    }
  }
  // Plain objects with no __class/__struct still implement Iterable/Indexable
  return "object";
}

std::optional<std::string> VM::getHostFunctionName(uint32_t index) const {
  if (index >= host_function_names_.size()) {
    return std::nullopt;
  }
  return host_function_names_[index];
}

void VM::trackExternalRoot(uint64_t root_id) {
  if (root_id != 0)
    tracked_external_roots_.push_back(root_id);
}

uint64_t VM::pinExternalRoot(const Value &value, const char *site) {
  uint64_t id = heap_.pinExternalRoot(value);
  static const bool trace = std::getenv("HAVEL_TRACE_PINS") != nullptr;
  if (trace)
    ::havel::info("[pins] pin id={} site={} value={} ref={}", id, site, toString(value),
                  value.isClosureId() ? value.asClosureId()
                                      : (value.isFunctionObjId() ? value.asFunctionObjId() : 0));
  return id;
}

bool VM::unpinExternalRoot(uint64_t root_id) {
  static const bool trace = std::getenv("HAVEL_TRACE_PINS") != nullptr;
  if (trace)
    ::havel::info("[pins] unpin id={}", root_id);
  return heap_.unpinExternalRoot(root_id);
}

std::optional<Value> VM::externalRootValue(uint64_t root_id) const {
  return heap_.externalRoot(root_id);
}

void VM::pinModuleCacheExports(const std::string &key, const Value &exports) {
  if (!exports.isObjectId())
    return;
  auto existing = module_cache_gc_roots_.find(key);
  if (existing != module_cache_gc_roots_.end() && existing->second != 0) {
    unpinExternalRoot(existing->second);
  }
  module_cache_gc_roots_[key] = pinExternalRoot(exports, "moduleCache");
}

} // namespace havel::compiler
