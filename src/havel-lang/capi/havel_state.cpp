// havel_state.cpp - C API state management
#include "havel.h"
#include "havel_cpp.hpp"
#include "../compiler/vm/ModuleCompilerHook.hpp"
#include "../compiler/vm/VM.hpp"
#include "core/Value.hpp"
#include "../ffi/FFITypes.hpp"
#include "../ffi/FFIMemory.hpp"
#include "../ffi/FFIAccessors.hpp"
#include "../ffi/FFICall.hpp"
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <array>
#include <memory>
#include <vector>
#include <string>
#include <unordered_map>
#include <optional>

enum class CoroutineState { DEAD, RUNNING, SUSPENDED, ERROR };

struct CApiIteration {
    havel::core::Value iterable = havel::core::Value::makeNull();
    uint32_t iterator_id = 0;
    uint64_t root_id = 0;
    size_t sidecar_index = 0;
    std::vector<std::string> object_keys;
    bool heap_iterator = false;
};

struct HavelState {
    std::shared_ptr<havel::compiler::VM> vm;
    std::vector<havel::core::Value> stack;
    std::unordered_map<std::string, havel::core::Value> globals;
    std::unordered_map<uint32_t, std::unordered_map<std::string, havel::core::Value>> tables;
    std::unordered_map<uint32_t, std::vector<havel::core::Value>> arrays;
    std::unordered_map<uint32_t, std::string> strings;
    std::vector<std::shared_ptr<void>> compiled_chunks;
    std::string last_error;
    HavelState* parent = nullptr;
    bool is_thread = false;
    CoroutineState coroutine_state = CoroutineState::DEAD;
    std::optional<havel::core::Value> yield_value;
    std::optional<havel::core::Value> coroutine_value;
    std::unordered_map<int, CApiIteration> iterations;
    uint32_t next_array_id = 1;
    uint32_t next_table_id = 1;
    uint32_t next_string_id = 1;
    void* user_data = nullptr;

    ~HavelState() {
        if (vm) {
            for (const auto& [_, iteration] : iterations) {
                if (iteration.root_id != 0) {
                    vm->getHeap().unpinExternalRoot(iteration.root_id);
                }
            }
        }
    }
};

#ifndef HAVEL_VERSION_STRING
#define HAVEL_VERSION_STRING "unknown"
#endif

static const char* HAVEL_VERSION = HAVEL_VERSION_STRING;

HavelState* havel_newstate() {
    auto* H = new HavelState();
    H->vm = std::make_shared<havel::compiler::VM>();
    return H;
}

void havel_close(HavelState* H) {
    if (H) delete H;
}

havel::compiler::VM* havel_cpp_vm(HavelState* H) {
    return H && H->vm ? H->vm.get() : nullptr;
}

uint64_t havel_cpp_register_callback(HavelState* H, int idx) {
    if (!H || !H->vm) return 0;
    int top = havel_gettop(H);
    int i = idx >= 0 ? idx : top + idx;
    if (i < 0 || i >= top) return 0;
    if (havel_pin_callable(H, idx) != HAVEL_OK) return 0;
    try {
        return H->vm->registerCallback(H->stack[i]);
    } catch (const std::exception& e) {
        H->last_error = e.what();
        return 0;
    }
}

void* havel_getuserdata(HavelState* H) {
    return H ? H->user_data : nullptr;
}

void havel_setuserdata(HavelState* H, void* data) {
    if (H) H->user_data = data;
}

HavelState* havel_newthread(HavelState* parent) {
    if (!parent || !parent->vm) return nullptr;
    auto* H = new HavelState();
    H->vm = parent->vm;
    H->parent = parent;
    H->is_thread = true;
    return H;
}

int havel_gettop(HavelState* H) {
    return static_cast<int>(H->stack.size());
}

void havel_settop(HavelState* H, int idx) {
    if (idx < 0) {
        size_t needed = H->stack.size() + static_cast<size_t>(-idx);
        if (needed > H->stack.size()) {
            H->last_error = "stack underflow";
        }
    } else {
        H->stack.resize(static_cast<size_t>(idx));
    }
}

void havel_pushvalue(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i >= 0 && i < t) {
        H->stack.push_back(H->stack[i]);
    } else {
        H->stack.push_back(havel::core::Value::makeNull());
    }
}

void havel_pop(HavelState* H, int n) {
    while (n-- > 0 && !H->stack.empty()) {
        H->stack.pop_back();
    }
}

void havel_remove(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i >= 0 && i < t) {
        H->stack.erase(H->stack.begin() + i);
    }
}

void havel_insert(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i >= 0 && i < t && !H->stack.empty()) {
        auto val = H->stack.back();
        H->stack.pop_back();
        H->stack.insert(H->stack.begin() + i, val);
    }
}

void havel_pushnil(HavelState* H) {
    H->stack.push_back(havel::core::Value::makeNull());
}

void havel_pushboolean(HavelState* H, int b) {
    H->stack.push_back(havel::core::Value::makeBool(b != 0));
}

void havel_pushnumber(HavelState* H, double n) {
    H->stack.push_back(havel::core::Value::makeDouble(n));
}

void havel_pushinteger(HavelState* H, int64_t n) {
    H->stack.push_back(havel::core::Value::makeInt(n));
}

void havel_pushstring(HavelState* H, const char* s) {
    if (s) {
        if (H->vm) {
            // Intern into the VM heap: one id space, one resolver. The
            // old private-counter + H->strings path pushed StringValIds
            // whose numeric ids collided with chunk string-table indices;
            // havel_tostring then resolved literal arguments to unrelated
            // previously-pushed strings (observed live).
            H->stack.push_back(havel::core::Value::makeStringId(
                H->vm->internHeapString(s)));
        } else {
            auto strId = H->next_string_id++;
            H->strings[strId] = s;
            H->stack.push_back(havel::core::Value::makeStringValId(strId));
        }
    } else {
        H->stack.push_back(havel::core::Value::makeNull());
    }
}

// Host functions build return values with havel_pusharray/havel_pushobject,
// which live in the C-API sidecar maps (H->arrays / H->tables). VM opcodes
// (ARRAY_GET, field access) resolve ids through the VM heap ONLY, so a
// sidecar id returned into a script is a dead reference - the script sees
// an empty array or "unknown array id" while the same value serialized
// through the C API looks fine (both id spaces start at 1, so they can
// even alias a wrong heap entry). Before handing a host result back to the
// VM, deep-copy sidecar values into heap objects/arrays. Non-aggregate
// values pass through; strings already intern into the heap when a VM
// exists (see havel_pushstring).
static havel::core::Value migrateSidecarToHeap(HavelState* H,
                                               const havel::core::Value& v,
                                               int depth = 0) {
    if (!H || !H->vm || depth > 8) return v;
    if (v.isObjectId()) {
        auto it = H->tables.find(v.asObjectId());
        if (it == H->tables.end()) return v;  // heap object (or dead) - pass through
        auto obj = H->vm->createHostObject();
        for (const auto& [key, val] : it->second) {
            H->vm->setHostObjectField(obj, key, migrateSidecarToHeap(H, val, depth + 1));
        }
        H->tables.erase(it);
        return havel::core::Value::makeObjectId(obj.id);
    }
    if (v.isArrayId()) {
        auto it = H->arrays.find(v.asArrayId());
        if (it == H->arrays.end()) return v;
        auto arr = H->vm->createHostArray();
        for (const auto& val : it->second) {
            H->vm->pushHostArrayValue(arr, migrateSidecarToHeap(H, val, depth + 1));
        }
        H->arrays.erase(it);
        return havel::core::Value::makeArrayId(arr.id);
    }
    return v;
}

void havel_pushcfunction(HavelState* H, HavelCFunction fn, const char* name) {
    if (!H || !H->vm || !fn || !name) return;
    try {
        auto hostFn = [fn, H](const std::vector<havel::core::Value>& args) -> havel::core::Value {
            H->stack.clear();
            for (const auto& arg : args) {
                H->stack.push_back(arg);
            }
            int result = fn(H);
            if (result == HAVEL_ERR) return havel::core::Value::makeNull();
            if (!H->stack.empty()) {
                havel::core::Value ret = H->stack.back();
                H->stack.pop_back();
                return migrateSidecarToHeap(H, ret);
            }
            return havel::core::Value::makeNull();
        };
        H->vm->registerHostFunction(name, hostFn);
        uint32_t idx = H->vm->getHostFunctionIndex(name);
        H->stack.push_back(havel::core::Value::makeHostFuncId(idx));
    } catch (const std::exception& e) {
        H->last_error = e.what();
    }
}

void havel_pushcfunction_with_ctx(HavelState* H, HavelCFunctionWithCtx fn, void* ctx, const char* name) {
    if (!H || !H->vm || !fn || !name) return;
    try {
        auto hostFn = [fn, ctx, H](const std::vector<havel::core::Value>& args) -> havel::core::Value {
            H->stack.clear();
            for (const auto& arg : args) {
                H->stack.push_back(arg);
            }
            int result = fn(H, ctx);
            if (result == HAVEL_ERR) return havel::core::Value::makeNull();
            if (!H->stack.empty()) {
                havel::core::Value ret = H->stack.back();
                H->stack.pop_back();
                return migrateSidecarToHeap(H, ret);
            }
            return havel::core::Value::makeNull();
        };
        H->vm->registerHostFunction(name, hostFn);
        uint32_t idx = H->vm->getHostFunctionIndex(name);
        H->stack.push_back(havel::core::Value::makeHostFuncId(idx));
    } catch (const std::exception& e) {
        H->last_error = e.what();
    }
}

void havel_pushobject(HavelState* H) {
    uint32_t id = H->next_table_id++;
    H->tables[id] = std::unordered_map<std::string, havel::core::Value>{};
    H->stack.push_back(havel::core::Value::makeObjectId(id));
}

void havel_pusharray(HavelState* H) {
    uint32_t id = H->next_array_id++;
    H->arrays[id] = std::vector<havel::core::Value>{};
    H->stack.push_back(havel::core::Value::makeArrayId(id));
}

int havel_type(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return HAVEL_TNIL;
    
    const auto& v = H->stack[i];
    if (v.isNull()) return HAVEL_TNIL;
    if (v.isBool()) return HAVEL_TBOOLEAN;
    if (v.isInt()) return HAVEL_TINT;
    if (v.isDouble()) return HAVEL_TFLOAT;
    if (v.isNumber()) return HAVEL_TNUMBER;
    if (v.isStringValId() || v.isStringId()) return HAVEL_TSTRING;
    if (v.isPtr()) return HAVEL_TPOINTER;
    if (v.isArrayId()) return HAVEL_TARRAY;
    if (v.isObjectId()) return HAVEL_TOBJECT;
    if (v.isFunctionObjId() || v.isClosureId() || v.isHostFuncId()) return HAVEL_TFUNCTION;
    if (v.isCoroutineId()) return HAVEL_TCOROUTINE;
    if (v.isThreadId()) return HAVEL_TTHREAD;
    if (v.isChannelId()) return HAVEL_TCHANNEL;
    if (v.isRangeId()) return HAVEL_TRANGE;
    if (v.isSetId()) return HAVEL_TSET;
    if (v.isEnumId()) return HAVEL_TENUM;
    if (v.isIteratorId()) return HAVEL_TITERATOR;
    return HAVEL_TOBJECT;
}

int havel_isnil(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TNIL; }
int havel_isboolean(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TBOOLEAN; }
int havel_isnumber(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TNUMBER; }
int havel_isstring(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TSTRING; }
int havel_isfunction(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TFUNCTION; }
int havel_isobject(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TOBJECT; }
int havel_isarray(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TARRAY; }
int havel_iscoroutine(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TCOROUTINE; }
int havel_isthread(HavelState* H, int idx) { return havel_type(H, idx) == HAVEL_TTHREAD; }

int havel_toboolean(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return 0;
    const auto& v = H->stack[i];
    return v.isBool() ? (v.asBool() ? 1 : 0) : 0;
}

double havel_tonumber(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return 0;
    const auto& v = H->stack[i];
    if (v.isDouble()) return v.asDouble();
    if (v.isInt()) return static_cast<double>(v.asInt());
    return 0.0;
}

int64_t havel_tointeger(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return 0;
    const auto& v = H->stack[i];
    if (v.isInt()) return v.asInt();
    if (v.isDouble()) return static_cast<int64_t>(v.asDouble());
    return 0;
}

const char* havel_tostring(HavelState* H, int idx) {
    // Host functions convert several arguments before copying them. One
    // shared string invalidates earlier results when the next assignment
    // frees its capacity, so rotate independent thread-local buffers.
    static thread_local std::array<std::string, 16> buffers;
    static thread_local size_t next_buffer = 0;
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return "";
    const auto& v = H->stack[i];
    auto& buf = buffers[next_buffer++ % buffers.size()];
    if (H->vm) {
        // Authoritative resolver for both VM id kinds (chunk-table
        // StringValId, heap StringId). H->strings must not be consulted
        // while a VM exists: its private-counter ids overlap the other
        // id spaces and resolve to unrelated strings (observed live).
        buf = H->vm->resolveStringKey(v);
        return buf.c_str();
    }
    // VM-less state: the C-API string table is all there is
    if (v.isStringValId()) {
        auto it = H->strings.find(v.asStringValId());
        if (it != H->strings.end()) return it->second.c_str();
    }
    buf = v.toString();
    return buf.c_str();
}

size_t havel_rawlen(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return 0;
    const auto& v = H->stack[i];
    if (v.isArrayId()) {
        auto it = H->arrays.find(v.asArrayId());
        if (it != H->arrays.end()) return it->second.size();
        // Heap arrays (script literals, migrated host results) live in
        // the VM heap, not the sidecar - count there instead of 0.
        if (H->vm) {
            if (auto* arr = H->vm->getHeap().array(v.asArrayId()))
                return arr->size();
        }
        return 0;
    }
    if (v.isObjectId()) {
        auto it = H->tables.find(v.asObjectId());
        if (it != H->tables.end()) return it->second.size();
        // Same for heap objects: host results are deep-copied into the
        // heap before reaching a script (see migrateSidecarToHeap), so
        // the REPL serializer needs the heap view to show their fields.
        if (H->vm) {
            if (auto* obj = H->vm->getHeap().object(v.asObjectId()))
                return obj->size();
        }
        return 0;
    }
    return 0;
}

void havel_getglobal(HavelState* H, const char* name) {
    if (H && H->vm) {
        auto it = H->vm->globals.find(name);
        if (it != H->vm->globals.end()) {
            H->stack.push_back(it->second);
            return;
        }
    }
    auto it = H->globals.find(name);
    if (it != H->globals.end()) {
        H->stack.push_back(it->second);
    } else {
        H->stack.push_back(havel::core::Value::makeNull());
    }
}

void havel_setglobal(HavelState* H, const char* name) {
    if (!H->stack.empty()) {
        H->globals[name] = H->stack.back();
        // Also set the VM's global: scripts compiled through the pipeline
        // resolve globals from the VM's globals at runtime (LOAD_GLOBAL),
        // so a sidecar-only write made C-API-set globals invisible to
        // scripts - setglobal was a no-op for them.
        if (H->vm) {
            H->vm->setGlobal(name, H->stack.back());
        }
        H->stack.pop_back();
    }
}

int havel_hasglobal(HavelState* H, const char* name) {
    return H->globals.find(name) != H->globals.end() ? 1 : 0;
}

void havel_getfield(HavelState* H, int idx, const char* key) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) {
        H->stack.push_back(havel::core::Value::makeNull());
        return;
    }
    const auto& v = H->stack[i];
    if (v.isObjectId()) {
        auto it = H->tables.find(v.asObjectId());
        if (it != H->tables.end()) {
            auto fieldIt = it->second.find(key);
            if (fieldIt != it->second.end()) {
                H->stack.push_back(fieldIt->second);
                return;
            }
        }
        // Heap objects (script literals, migrated host results) keep
        // their fields in the VM heap - read there before giving up.
        if (H->vm) {
            auto field = H->vm->getHostObjectField(
                havel::compiler::ObjectRef{v.asObjectId(), true}, key);
            if (!field.isNull()) {
                H->stack.push_back(field);
                return;
            }
        }
    }
    H->stack.push_back(havel::core::Value::makeNull());
}

void havel_setfield(HavelState* H, int idx, const char* key) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t || H->stack.empty()) return;
    const auto& v = H->stack[i];
    auto val = H->stack.back();
    H->stack.pop_back();
    if (v.isObjectId()) {
        auto it = H->tables.find(v.asObjectId());
        if (it != H->tables.end()) {
            it->second[key] = val;
        }
    }
}

void havel_getindex(HavelState* H, int idx, int i) {
    int t = havel_gettop(H);
    int arr_idx = idx >= 0 ? idx : t + idx;
    if (arr_idx < 0 || arr_idx >= t) {
        H->stack.push_back(havel::core::Value::makeNull());
        return;
    }
    const auto& v = H->stack[arr_idx];
    if (v.isArrayId()) {
        auto arrId = v.asArrayId();
        // C-API sidecar array first (pusharray/arrayappend created it)...
        auto it = H->arrays.find(arrId);
        if (it != H->arrays.end()) {
            if (i >= 0 && i < static_cast<int>(it->second.size())) {
                H->stack.push_back(it->second[static_cast<size_t>(i)]);
            } else {
                H->stack.push_back(havel::core::Value::makeNull());
            }
            return;
        }
        // ...then the VM heap: script-created arrays ([1,2,3]) live there
        // with ids from a separate space. Without this fallback they
        // serialized as [] (operator[] even INSERTED an empty sidecar
        // entry for the heap id).
        if (H->vm) {
            if (auto* arr = H->vm->getHeap().array(arrId)) {
                if (i >= 0 && i < static_cast<int>(arr->size())) {
                    H->stack.push_back((*arr)[static_cast<size_t>(i)]);
                    return;
                }
            }
        }
    }
    H->stack.push_back(havel::core::Value::makeNull());
}

void havel_setindex(HavelState* H, int idx, int i) {
    int t = havel_gettop(H);
    int arr_idx = idx >= 0 ? idx : t + idx;
    if (arr_idx < 0 || arr_idx >= t || H->stack.empty()) return;
    const auto& v = H->stack[arr_idx];
    auto val = H->stack.back();
    H->stack.pop_back();
    if (v.isArrayId()) {
        auto it = H->arrays.find(v.asArrayId());
        if (it != H->arrays.end() && i >= 0) {
            // The slot has to exist before it is written: padding to i
            // leaves the vector one element short and the assignment
            // below then writes past its end.
            if (it->second.size() <= static_cast<size_t>(i)) {
                it->second.resize(static_cast<size_t>(i) + 1,
                                  havel::core::Value::makeNull());
            }
            it->second[static_cast<size_t>(i)] = val;
        }
    }
}

static void releaseIteration(HavelState* H, int idx) {
    auto it = H->iterations.find(idx);
    if (it == H->iterations.end()) return;
    if (H->vm && it->second.root_id != 0) {
        H->vm->getHeap().unpinExternalRoot(it->second.root_id);
    }
    H->iterations.erase(it);
}

int havel_iternext(HavelState* H, int idx) {
    if (!H || !H->vm) return 0;
    const int top = havel_gettop(H);
    const int i = idx >= 0 ? idx : top + idx;
    if (i < 0 || i >= top) {
        H->last_error = "iteration index out of range";
        return 0;
    }

    const auto iterable = H->stack[i];
    auto existing = H->iterations.find(i);
    if (existing != H->iterations.end() && existing->second.iterable != iterable) {
        releaseIteration(H, i);
    }
    if (H->iterations.find(i) == H->iterations.end()) {
        CApiIteration iteration;
        iteration.iterable = iterable;
        if (iterable.isObjectId()) {
            auto table = H->tables.find(iterable.asObjectId());
            if (table != H->tables.end()) {
                iteration.object_keys.reserve(table->second.size());
                for (const auto& [key, _] : table->second) {
                    iteration.object_keys.push_back(key);
                }
            }
        }
        const bool sidecar_array = iterable.isArrayId() &&
                                   H->arrays.find(iterable.asArrayId()) != H->arrays.end();
        const bool sidecar_object = iterable.isObjectId() &&
                                    H->tables.find(iterable.asObjectId()) != H->tables.end();
        if (!sidecar_array && !sidecar_object) {
            iteration.heap_iterator = true;
            iteration.iterator_id = iterable.isIteratorId()
                                        ? iterable.asIteratorId()
                                        : H->vm->createIterator(iterable).id;
            iteration.root_id = H->vm->getHeap().pinExternalRoot(
                havel::core::Value::makeIteratorId(iteration.iterator_id));
        }
        H->iterations.emplace(i, std::move(iteration));
    }

    auto& iteration = H->iterations.at(i);
    if (!iteration.heap_iterator && iterable.isArrayId()) {
        auto array = H->arrays.find(iterable.asArrayId());
        if (array == H->arrays.end() || iteration.sidecar_index >= array->second.size()) {
            releaseIteration(H, i);
            return 0;
        }
        H->stack.push_back(havel::core::Value::makeInt(iteration.sidecar_index));
        H->stack.push_back(array->second[iteration.sidecar_index++]);
        return 1;
    }
    if (!iteration.heap_iterator && iterable.isObjectId()) {
        auto table = H->tables.find(iterable.asObjectId());
        if (table == H->tables.end() || iteration.sidecar_index >= iteration.object_keys.size()) {
            releaseIteration(H, i);
            return 0;
        }
        const auto& key = iteration.object_keys[iteration.sidecar_index++];
        havel_pushstring(H, key.c_str());
        auto value = table->second.find(key);
        H->stack.push_back(value != table->second.end() ? value->second
                                                       : havel::core::Value::makeNull());
        return 1;
    }

    const auto step = H->vm->iteratorNext({iteration.iterator_id});
    if (!step.isObjectId()) {
        releaseIteration(H, i);
        H->last_error = "iterator returned an invalid result";
        return 0;
    }
    const havel::compiler::ObjectRef result{step.asObjectId(), true};
    const auto done = H->vm->getHostObjectField(result, "done");
    if (done.isBool() && done.asBool()) {
        releaseIteration(H, i);
        return 0;
    }
    H->stack.push_back(H->vm->getHostObjectField(result, "first"));
    H->stack.push_back(H->vm->getHostObjectField(result, "second"));
    return 1;
}

void havel_arrayappend(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t || H->stack.empty()) return;
    const auto& v = H->stack[i];
    auto val = H->stack.back();
    H->stack.pop_back();
    if (v.isArrayId()) {
        // The old bounds check compared the array id against the NUMBER of
        // sidecar arrays, so the first array (id 1, one entry in the map)
        // failed the check and every append was dropped.
        auto it = H->arrays.find(v.asArrayId());
        if (it != H->arrays.end()) {
            it->second.push_back(val);
        }
    }
}

int havel_arraylen(HavelState* H, int idx) {
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return 0;
    const auto& v = H->stack[i];
    if (v.isArrayId()) {
        // Sidecar arrays (havel_pusharray) first; VM-heap arrays
        // (script literals like [1,2,3]) fall back to the heap so they
        // report their real length instead of 0 - and operator[] no
        // longer inserts an empty sidecar entry for heap ids.
        auto it = H->arrays.find(v.asArrayId());
        if (it != H->arrays.end()) {
            return static_cast<int>(it->second.size());
        }
        if (H->vm) {
            if (auto* arr = H->vm->getHeap().array(v.asArrayId())) {
                return static_cast<int>(arr->size());
            }
        }
    }
    return 0;
}

void havel_call(HavelState* H, int nargs, int nresults) {
    if (!H || !H->vm) return;
    int top = havel_gettop(H);
    if (nargs < 0 || nargs >= top) return;
    int func_idx = top - nargs - 1;
    if (func_idx < 0) return;
    havel::core::Value funcVal = H->stack[func_idx];
    std::vector<havel::core::Value> args;
    for (int i = func_idx + 1; i < top; i++) {
        args.push_back(H->stack[i]);
    }
    H->stack.resize(func_idx);
    try {
        havel::core::Value result = H->vm->callFunction(funcVal, args);
        if (nresults != 0) {
            H->stack.push_back(result);
        }
    } catch (const std::exception& e) {
        H->last_error = e.what();
        if (nresults != 0) {
            H->stack.push_back(havel::core::Value::makeNull());
        }
    }
}

const char* havel_lasterror(HavelState* H) {
    if (!H) return "";
    return H->last_error.c_str();
}

int havel_pcall(HavelState* H, int nargs, int nresults, int msgh) {
    if (!H || !H->vm) return HAVEL_ERR;
    int top = havel_gettop(H);
    if (nargs < 0 || nargs >= top) return HAVEL_ERR;
    int func_idx = top - nargs - 1;
    if (func_idx < 0) return HAVEL_ERR;
    havel::core::Value funcVal = H->stack[func_idx];
    std::vector<havel::core::Value> args;
    for (int i = func_idx + 1; i < top; i++) {
        args.push_back(H->stack[i]);
    }
    H->stack.resize(func_idx);
    try {
        havel::core::Value result = H->vm->callFunction(funcVal, args);
        if (nresults != 0) {
            H->stack.push_back(result);
        }
        return HAVEL_OK;
    } catch (const std::exception& e) {
        H->last_error = e.what();
        if (nresults != 0) {
            H->stack.push_back(havel::core::Value::makeNull());
        }
        return HAVEL_ERR;
    }
}

static std::vector<uint64_t> pinCApiRoots(HavelState* H);
static void unpinCApiRoots(HavelState* H, std::vector<uint64_t>& roots);

int havel_resume(HavelState* main, HavelState* thread, int nargs) {
    if (!main || !thread || !main->vm || main->vm != thread->vm) return HAVEL_ERR;
    if (thread == main || (thread->is_thread && thread->parent != main)) return HAVEL_ERR;
    if (thread->coroutine_state == CoroutineState::RUNNING ||
        thread->coroutine_state == CoroutineState::ERROR ||
        (thread->coroutine_state == CoroutineState::DEAD && thread->coroutine_value)) {
        thread->last_error = "coroutine is not resumable";
        return HAVEL_ERR;
    }

    const int top = havel_gettop(thread);
    if (nargs < 0 || (!thread->coroutine_value && nargs >= top) ||
        (thread->coroutine_value && nargs != top)) {
        thread->last_error = "invalid coroutine argument count";
        return HAVEL_ERR;
    }

    auto roots = pinCApiRoots(thread);
    try {
        havel::core::Value result;
        if (!thread->coroutine_value) {
            const int function_index = top - nargs - 1;
            const auto function = thread->stack[function_index];
            std::vector<havel::core::Value> args(
                thread->stack.begin() + function_index + 1, thread->stack.end());
            thread->stack.resize(function_index);
            result = thread->vm->callFunction(function, args);
            if (result.isCoroutineId()) {
                thread->coroutine_value = result;
                roots.push_back(thread->vm->getHeap().pinExternalRoot(result));
                result = thread->vm->callFunction(result, {});
            } else {
                thread->coroutine_state = CoroutineState::DEAD;
            }
        } else {
            auto* coroutine = thread->vm->getHeap().coroutine(
                thread->coroutine_value->asCoroutineId());
            if (!coroutine || coroutine->state == havel::compiler::GCHeap::Coroutine::Done) {
                thread->coroutine_state = CoroutineState::DEAD;
                unpinCApiRoots(thread, roots);
                thread->last_error = "coroutine is not resumable";
                return HAVEL_ERR;
            }
            coroutine->yield_values.assign(thread->stack.begin(), thread->stack.end());
            thread->stack.clear();
            result = thread->vm->callFunction(*thread->coroutine_value, {});
        }

        if (thread->coroutine_value) {
            const auto* coroutine = thread->vm->getHeap().coroutine(
                thread->coroutine_value->asCoroutineId());
            const bool done = !coroutine ||
                              coroutine->state == havel::compiler::GCHeap::Coroutine::Done;
            thread->coroutine_state = done ? CoroutineState::DEAD : CoroutineState::SUSPENDED;
        }
        main->stack.push_back(result);
        unpinCApiRoots(thread, roots);
        return thread->coroutine_state == CoroutineState::SUSPENDED ? HAVEL_YIELD : HAVEL_OK;
    } catch (const std::exception& e) {
        unpinCApiRoots(thread, roots);
        thread->coroutine_state = CoroutineState::ERROR;
        thread->last_error = e.what();
        main->last_error = e.what();
        return HAVEL_ERR;
    }
}

int havel_yield(HavelState* H, int nresults) {
    if (!H) return HAVEL_ERR;
    if (nresults < 0 || nresults > havel_gettop(H)) return HAVEL_ERR;
    H->coroutine_state = CoroutineState::SUSPENDED;
    while (nresults-- > 0 && !H->stack.empty()) {
        if (H->parent) H->parent->stack.push_back(H->stack.back());
        H->stack.pop_back();
    }
    return HAVEL_YIELD;
}

int havel_status(HavelState* H, HavelState* thread) {
    if (!H || !thread) return HAVEL_ERR;
    switch (thread->coroutine_state) {
        case CoroutineState::DEAD: return HAVEL_DEAD;
        case CoroutineState::ERROR: return HAVEL_ERR;
        case CoroutineState::SUSPENDED: return HAVEL_YIELD;
        default: return HAVEL_OK;
    }
}

void havel_error(HavelState* H, const char* fmt, ...) {
    char buf[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    H->last_error = buf;
}

const char* havel_errmsg(HavelState* H) {
    return H->last_error.c_str();
}

static void pinCApiValue(HavelState* H, const havel::core::Value& value,
                         std::vector<uint64_t>& roots, int depth = 0) {
    if (!H->vm || value.isNull() || depth > 64) return;
    if (value.isObjectId()) {
        auto table = H->tables.find(value.asObjectId());
        if (table != H->tables.end()) {
            for (const auto& [_, field] : table->second) {
                pinCApiValue(H, field, roots, depth + 1);
            }
            return;
        }
    }
    if (value.isArrayId()) {
        auto array = H->arrays.find(value.asArrayId());
        if (array != H->arrays.end()) {
            for (const auto& element : array->second) {
                pinCApiValue(H, element, roots, depth + 1);
            }
            return;
        }
    }
    roots.push_back(H->vm->getHeap().pinExternalRoot(value));
}

static std::vector<uint64_t> pinCApiRoots(HavelState* H) {
    std::vector<uint64_t> roots;
    for (const auto& value : H->stack) pinCApiValue(H, value, roots);
    for (const auto& [_, value] : H->globals) pinCApiValue(H, value, roots);
    for (const auto& [_, iteration] : H->iterations) {
        pinCApiValue(H, iteration.iterable, roots);
    }
    if (H->coroutine_value) pinCApiValue(H, *H->coroutine_value, roots);
    return roots;
}

static void unpinCApiRoots(HavelState* H, std::vector<uint64_t>& roots) {
    for (auto it = roots.rbegin(); it != roots.rend(); ++it) {
        if (*it != 0) H->vm->getHeap().unpinExternalRoot(*it);
    }
    roots.clear();
}

void havel_gc(HavelState* H, int what) {
    if (!H || !H->vm) return;
    if (what == HAVEL_GC_STOP) {
        H->vm->suspendGC();
        return;
    }
    if (what != HAVEL_GC_COLLECT && what != HAVEL_GC_RESTART) {
        H->last_error = "unknown garbage collection operation";
        return;
    }

    auto roots = pinCApiRoots(H);
    try {
        if (what == HAVEL_GC_RESTART) {
            H->vm->resumeGC();
        } else {
            H->vm->runGarbageCollection();
        }
        unpinCApiRoots(H, roots);
    } catch (const std::exception& e) {
        unpinCApiRoots(H, roots);
        H->last_error = e.what();
    }
}

int havel_loadstring(HavelState* H, const char* s, const char* name) {
    if (!H || !s) return HAVEL_ERR;
    if (!H->vm) return HAVEL_ERR;
  try {
    std::string unitName = name ? name : "entry";

    // Compile-and-execute goes through the compiler hook so the runtime
    // archive keeps no dependency on the pipeline. A runtime-only build
    // without the SDK reports NoCompiler here instead of failing to link.
    havel::compiler::SourceExecuteOptions opts;
    opts.compile_unit_name = unitName;
    opts.vm_override = H->vm.get();

    auto compiled = havel::compiler::ModuleCompilerHook::instance().compileAndExecute(s, "__main__", opts);
    if (compiled.status != havel::compiler::SourceCompileStatus::Ok) {
        H->last_error = compiled.error;
        return HAVEL_ERR;
    }

    for (const auto& kv : H->vm->globals) {
        if (H->globals.find(kv.first) == H->globals.end()) {
            H->globals[kv.first] = kv.second;
        }
    }
    H->stack.push_back(compiled.return_value);
        return HAVEL_OK;
    } catch (const std::exception& e) {
        H->last_error = e.what();
        return HAVEL_ERR;
    }
}

int havel_loadfile(HavelState* H, const char* filename) {
    if (!H || !filename) return HAVEL_ERR;
    try {
        std::FILE* f = std::fopen(filename, "rb");
        if (!f) {
            H->last_error = "cannot open file";
            return HAVEL_ERR;
        }
        std::fseek(f, 0, SEEK_END);
        long len = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::string source(len, '\0');
        std::fread(&source[0], 1, len, f);
        std::fclose(f);
        return havel_loadstring(H, source.c_str(), filename);
    } catch (const std::exception& e) {
        H->last_error = e.what();
        return HAVEL_ERR;
    }
}

void havel_require(HavelState* H, const char* name) {
    if (!H || !name || !H->vm) return;
    try {
        auto exports = H->vm->loadModule(name);
        H->stack.push_back(exports);
    } catch (const std::exception& e) {
        H->last_error = e.what();
        H->stack.push_back(havel::core::Value::makeNull());
    }
}

void havel_register_cmodule(HavelState* H, const char* name, int (*init)(HavelState*)) {
  if (!H || !name || !init || !H->vm) return;

  try {
    int result = init(H);
    if (result == HAVEL_ERR) {
      H->last_error = "cmodule init failed";
      return;
    }

    for (const auto& [key, val] : H->globals) {
      H->vm->setGlobal(key, val);
    }
  } catch (const std::exception& e) {
    H->last_error = e.what();
  }
}

void havel_add_search_path(HavelState* H, const char* path) {
    if (H && H->vm && path) {
        H->vm->addModuleSearchPath(path);
    }
}

void havel_clear_module_cache(HavelState* H) {
    if (H && H->vm) {
        H->vm->moduleLoader().clearCache();
    }
}

const char* havel_version(void) { return HAVEL_VERSION; }
int havel_version_major(void) { return 0; }
int havel_version_minor(void) { return 1; }
int havel_version_patch(void) { return 0; }

// ========================================================================
// FFI type, memory, declaration, and dynamic-loader implementations
// ========================================================================

int havel_ffi_typeid(HavelState* H, const char* ctype) {
    (void)H;
    if (!ctype) return 0;
    auto type = havel::ffi::FFITypeRegistry::from_name(ctype);
    if (!type) return 0;
    return havel::ffi::FFITypeRegistry::type_id(type);
}

size_t havel_ffi_sizeof(HavelState* H, const char* ctype) {
    (void)H;
    if (!ctype) return 0;
    auto type = havel::ffi::FFITypeRegistry::from_name(ctype);
    if (!type) return 0;
    return havel::ffi::FFITypeRegistry::size_of(type);
}

size_t havel_ffi_alignof(HavelState* H, const char* ctype) {
    (void)H;
    if (!ctype) return 1;
    auto type = havel::ffi::FFITypeRegistry::from_name(ctype);
    if (!type) return 1;
    return havel::ffi::FFITypeRegistry::align_of(type);
}

void* havel_ffi_alloc(HavelState* H, const char* ctype, size_t count) {
    (void)H;
    if (!ctype || count == 0) return nullptr;
    auto type = havel::ffi::FFITypeRegistry::from_name(ctype);
    if (!type) return nullptr;
    if (count > 1 && type->kind != havel::ffi::FFITypeKind::ARRAY) {
        type = havel::ffi::FFITypeRegistry::array_type(type, count);
    }
    return havel::ffi::FFIMemory::alloc(type);
}

void havel_ffi_free(HavelState* H, void* ptr) {
    (void)H;
    havel::ffi::FFIMemory::free(ptr);
}

void* havel_ffi_cast(HavelState* H, const char* ctype, void* ptr) {
    (void)H;
    if (!ctype || !ptr) return nullptr;
    auto type = havel::ffi::FFITypeRegistry::from_name(ctype);
    if (!type) return nullptr;
    return havel::ffi::FFIMemory::cast(ptr, type);
}

int8_t havel_ffi_get_int8(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_int8(ptr);
}

int16_t havel_ffi_get_int16(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_int16(ptr);
}

int32_t havel_ffi_get_int32(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_int32(ptr);
}

int64_t havel_ffi_get_int64(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_int64(ptr);
}

uint8_t havel_ffi_get_uint8(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_uint8(ptr);
}

uint16_t havel_ffi_get_uint16(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_uint16(ptr);
}

uint32_t havel_ffi_get_uint32(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_uint32(ptr);
}

uint64_t havel_ffi_get_uint64(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_uint64(ptr);
}

float havel_ffi_get_float(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_float32(ptr);
}

double havel_ffi_get_double(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_float64(ptr);
}

void* havel_ffi_get_pointer(HavelState* H, void* ptr) {
    (void)H;
    return havel::ffi::get_pointer(ptr);
}

void havel_ffi_set_int8(HavelState* H, void* ptr, int8_t val) {
    (void)H;
    havel::ffi::set_int8(ptr, val);
}

void havel_ffi_set_int16(HavelState* H, void* ptr, int16_t val) {
    (void)H;
    havel::ffi::set_int16(ptr, val);
}

void havel_ffi_set_int32(HavelState* H, void* ptr, int32_t val) {
    (void)H;
    havel::ffi::set_int32(ptr, val);
}

void havel_ffi_set_int64(HavelState* H, void* ptr, int64_t val) {
    (void)H;
    havel::ffi::set_int64(ptr, val);
}

void havel_ffi_set_uint8(HavelState* H, void* ptr, uint8_t val) {
    (void)H;
    havel::ffi::set_uint8(ptr, val);
}

void havel_ffi_set_uint16(HavelState* H, void* ptr, uint16_t val) {
    (void)H;
    havel::ffi::set_uint16(ptr, val);
}

void havel_ffi_set_uint32(HavelState* H, void* ptr, uint32_t val) {
    (void)H;
    havel::ffi::set_uint32(ptr, val);
}

void havel_ffi_set_uint64(HavelState* H, void* ptr, uint64_t val) {
    (void)H;
    havel::ffi::set_uint64(ptr, val);
}

void havel_ffi_set_float(HavelState* H, void* ptr, float val) {
    (void)H;
    havel::ffi::set_float32(ptr, val);
}

void havel_ffi_set_double(HavelState* H, void* ptr, double val) {
    (void)H;
    havel::ffi::set_float64(ptr, val);
}

void havel_ffi_set_pointer(HavelState* H, void* ptr, void* val) {
    (void)H;
    havel::ffi::set_pointer(ptr, val);
}

void havel_ffi_cdef(HavelState* H, const char* cdecl) {
    if (!H || !cdecl) return;
    auto decls = havel::ffi::FFICall::parse_cdef(cdecl);
    for (const auto& decl : decls) {
        if (!havel::ffi::FFICall::register_declaration(decl)) {
            H->last_error = "invalid FFI declaration: " + decl.name;
            return;
        }
    }
}

void* havel_ffi_load(HavelState* H, const char* path) {
    (void)H;
    if (!path) return nullptr;
    return havel::ffi::FFICall::load_library(path);
}

void havel_ffi_unload(HavelState* H, void* handle) {
    (void)H;
    havel::ffi::FFICall::unload_library(handle);
}

void* havel_ffi_sym(HavelState* H, void* handle, const char* name) {
    (void)H;
    if (!name) return nullptr;
    return havel::ffi::FFICall::get_symbol(handle, name);
}


// Call a function defined in the script by name, using the VM's stored main chunk
int havel_call_named_function(HavelState* H, const char* name) {
    if (!H || !H->vm || !name) return HAVEL_ERR;
    try {
        auto* chunk = H->vm->getMainChunk().get();
        if (!chunk) { H->last_error = "no main chunk"; return HAVEL_ERR; }
        auto result = H->vm->execute(*chunk, name);
        H->stack.push_back(result);
        return HAVEL_OK;
    } catch (const std::exception& e) {
        H->last_error = e.what();
        return HAVEL_ERR;
    }
}
void* havel_pin_main_chunk(HavelState* H) {
    if (!H || !H->vm) return nullptr;
    auto* holder = new std::shared_ptr<havel::compiler::BytecodeChunk>(H->vm->getMainChunk());
    return holder;
}

void havel_restore_chunk(HavelState* H, void* pin) {
    if (!H || !H->vm || !pin) return;
    auto* holder = (std::shared_ptr<havel::compiler::BytecodeChunk>*)pin;
    // setMainChunkShared also resets current_chunk to the restored chunk,
    // so later closure invocations resolve in the pinned chunk
    H->vm->setMainChunkShared(*holder);
    delete holder;
}

int havel_pin_callable(HavelState* H, int idx) {
    if (!H || !H->vm) return HAVEL_ERR;
    int t = havel_gettop(H);
    int i = idx >= 0 ? idx : t + idx;
    if (i < 0 || i >= t) return HAVEL_ERR;
    try {
        havel::core::Value pinned = H->vm->pinCallableAsClosure(H->stack[i]);
        if (pinned.isNull()) return HAVEL_ERR;
        H->stack[i] = pinned;
        return HAVEL_OK;
    } catch (const std::exception& e) {
        H->last_error = e.what();
        return HAVEL_ERR;
    }
}
