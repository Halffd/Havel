#include "GC.hpp"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <limits>
#include "utils/Logger.hpp"
#include "common/Debug.hpp"
#include "../../ffi/FFIMemory.hpp"

namespace havel::compiler {

namespace {

constexpr size_t kMinAllocationBudget = 256;
constexpr size_t kMaxAllocationBudget = 1 << 20;
constexpr size_t kDefaultWorkBudget = 1024;
constexpr size_t kMaxIterationsPerStep = 100000;

template <typename Map>
void compactIfShrunk(Map& m, size_t load_factor_threshold) {
    if (m.empty()) {
        m = Map();
        return;
    }
    size_t bucket_count = m.bucket_count();
    if (bucket_count > m.size() * load_factor_threshold) {
        Map compacted;
        compacted.reserve(m.size());
        for (auto& kv : m) {
            compacted.insert(std::move(kv));
        }
        m = std::move(compacted);
    }
}

}

void GCHeap::checkHeapLimit(size_t extra_bytes) {
    uint64_t current = approx_heap_bytes_.load(std::memory_order_relaxed);
    if (current + extra_bytes > heap_max_bytes_) {
        throw std::runtime_error("VM out of memory: heap limit exceeded (" +
            std::to_string(heap_max_bytes_) + " bytes)");
    }
}

void GCHeap::addHeapBytes(size_t bytes) {
    approx_heap_bytes_.fetch_add(bytes, std::memory_order_relaxed);
}

void GCHeap::subHeapBytes(size_t bytes) {
uint64_t cur = approx_heap_bytes_.load(std::memory_order_relaxed);
while (cur >= bytes) {
if (approx_heap_bytes_.compare_exchange_weak(cur, cur - bytes,
std::memory_order_relaxed, std::memory_order_relaxed)) {
return;
}
}
approx_heap_bytes_.store(0, std::memory_order_relaxed);
}

void GCHeap::stopAllIntervals() {
  for (auto &kv : intervals_) {
    if (kv.second) {
      kv.second->stop();
    }
  }
}

void GCHeap::stopAllTimeouts() {
  for (auto &kv : timeouts_) {
    if (kv.second) {
      kv.second->cancel();
    }
  }
}

void GCHeap::reset() {
    closures_.clear();
    arrays_.clear();
    objects_.clear();
    sets_.clear();
    ranges_.clear();
    iterators_.clear();
    bound_methods_.clear();
    strings_.clear();
    enums_.clear();
    enumTypes_.clear();
    threads_.clear();
    intervals_.clear();
    timeouts_.clear();
    channels_.clear();
    coroutines_.clear();
    errors_.clear();

    next_closure_id_ = 1;
    next_array_id_ = 1;
    next_object_id_ = 1;
    next_set_id_ = 1;
    next_range_id_ = 1;
    next_iterator_id_ = 1;
    next_bound_method_id_ = 1;
    next_string_id_ = 1;
    next_thread_id_ = 1;
    next_interval_id_ = 1;
    next_timeout_id_ = 1;
    next_channel_id_ = 1;
next_coroutine_id_ = 1;
next_error_id_ = 1;
next_enum_id_ = 1;

    allocations_since_last_ = 0;
    recovered_in_cycle_ = 0;
    external_roots_.clear();
    external_roots_active_.clear();
    next_external_root_id_ = 1;
    collections_ = 0;
    last_pause_ns_ = 0;
    total_recovered_ = 0;
    gc_state_ = IncrementalState::Idle;
    collection_requested_ = false;

    mark_worklist_.clear();
    marked_arrays_.clear();
    marked_objects_.clear();
    marked_sets_.clear();
    marked_closures_.clear();
    marked_strings_.clear();
    marked_iterators_.clear();
    marked_bound_methods_.clear();
    marked_ranges_.clear();
    marked_errors_.clear();
    marked_enums_.clear();
    marked_coroutines_.clear();
    marked_threads_.clear();
    marked_intervals_.clear();
    marked_timeouts_.clear();
    marked_channels_.clear();
  marked_waitgroups_.clear();

    array_ages_.clear();
    object_ages_.clear();
    set_ages_.clear();
    closure_ages_.clear();
    string_ages_.clear();
    old_arrays_.clear();
    old_objects_.clear();
    old_sets_.clear();
    old_closures_.clear();
    old_strings_.clear();

    current_collection_full_ = false;
    minor_collections_since_full_ = 0;

    root_stack_snapshot_.clear();
    root_locals_snapshot_.clear();
    root_globals_ptr_ = nullptr;
    root_closures_snapshot_.clear();
    open_local_reader_snapshot_ = {};

    sweep_keys_.clear();
    sweep_index_ = 0;
    sweep_phase_ = IncrementalState::Idle;
}

ClosureRef GCHeap::allocateClosure(RuntimeClosure closure) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  size_t est = sizeof(RuntimeClosure) + closure.upvalues.size() * sizeof(std::shared_ptr<UpvalueCell>);
  checkHeapLimit(est);
  const uint32_t id = next_closure_id_++;
  closures_.emplace(id, std::move(closure));
  closure_ages_[id] = 0;
  old_closures_.erase(id);
  addHeapBytes(est);
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return ClosureRef{.id = id};
}

StringRef GCHeap::allocateString(std::string value) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  size_t est = value.size() + 1;
  checkHeapLimit(est);
  const uint32_t id = next_string_id_++;
  strings_.emplace(id, std::move(value));
  addHeapBytes(est);
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return StringRef{.id = id};
}

std::string *GCHeap::string(uint32_t id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = strings_.find(id);
    return it == strings_.end() ? nullptr : &it->second;
}

const std::string *GCHeap::string(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = strings_.find(id);
    return it == strings_.end() ? nullptr : &it->second;
}

GCHeap::StringCursorRef GCHeap::allocateStringCursor(uint32_t string_id) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  const uint32_t id = next_string_cursor_id_++;
  string_cursors_.emplace(id, StringCursor{.string_id = string_id, .byte_pos = 0, .codepoint_index = 0});
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return StringCursorRef{.id = id};
}

GCHeap::StringCursor *GCHeap::stringCursor(uint32_t id) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = string_cursors_.find(id);
  return it == string_cursors_.end() ? nullptr : &it->second;
}

const GCHeap::StringCursor *GCHeap::stringCursor(uint32_t id) const {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = string_cursors_.find(id);
  return it == string_cursors_.end() ? nullptr : &it->second;
}

ArrayRef GCHeap::allocateArray() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  size_t est = sizeof(ArrayEntry);
  checkHeapLimit(est);
  const uint32_t id = next_array_id_++;
  arrays_[id] = {};
  array_ages_[id] = 0;
  old_arrays_.erase(id);
  addHeapBytes(est);
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return ArrayRef{.id = id};
}

uint64_t GCHeap::arrayVersion(uint32_t id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = arrays_.find(id);
    return it == arrays_.end() ? 0 : it->second.version.load(std::memory_order_relaxed);
}

void GCHeap::bumpArrayVersion(uint32_t id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = arrays_.find(id);
    if (it != arrays_.end()) {
        it->second.version.fetch_add(1, std::memory_order_relaxed);
    }
}

ObjectRef GCHeap::allocateObject(bool sorted) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    size_t est = sizeof(ObjectEntry);
    checkHeapLimit(est);
    const uint32_t id = next_object_id_++;
    ObjectEntry entry;
    entry.sorted = sorted;
    auto [it, inserted] = objects_.emplace(id, std::move(entry));
    if (!inserted) {
        it->second.sorted = sorted;
    }
    object_ages_[id] = 0;
    old_objects_.erase(id);
    addHeapBytes(est);
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return ObjectRef{.id = id, .sorted = sorted};
}

SetRef GCHeap::allocateSet() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    size_t est = sizeof(std::unordered_map<std::string, Value>);
    checkHeapLimit(est);
    const uint32_t id = next_set_id_++;
    sets_[id] = {};
    set_versions_[id] = 1;
    set_ages_[id] = 0;
    old_sets_.erase(id);
    addHeapBytes(est);
  cached_object_count_.fetch_add(1, std::memory_order_relaxed);
  allocations_since_last_++;
  total_allocations_.fetch_add(1, std::memory_order_relaxed);
  if (allocation_counter_) {
    allocation_counter_->fetch_add(1, std::memory_order_relaxed);
  }
  return SetRef{.id = id};
}

void GCHeap::bumpSetVersion(uint32_t id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = set_versions_.find(id);
    if (it != set_versions_.end()) {
        ++it->second;
    }
}

RangeRef GCHeap::allocateRange(int64_t start, int64_t end, int64_t step) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
size_t est = sizeof(Range);
    checkHeapLimit(est);
    const uint32_t id = next_range_id_++;
    Range range;
    range.start = start;
    range.end = end;
    range.step = step;
    ranges_[id] = range;
    addHeapBytes(est);
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return RangeRef{.id = id};
}

ErrorRef GCHeap::allocateError(const std::string &errorType,
const std::string &message,
const std::string &stackTrace, uint32_t line, uint32_t column) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
size_t est = errorType.size() + message.size() + stackTrace.size() + sizeof(ErrorObject);
    checkHeapLimit(est);
    const uint32_t id = next_error_id_++;
    errors_[id] = ErrorObject(errorType, message, stackTrace, line, column);
    addHeapBytes(est);
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return ErrorRef{.id = id};
}

IteratorRef GCHeap::allocateIterator(const Value &iterable) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
size_t est = sizeof(Iterator);
    checkHeapLimit(est);
    const uint32_t id = next_iterator_id_++;
    Iterator iter;
    iter.iterable = iterable;
    iter.index = 0;

    if (iterable.isObjectId()) {
        auto *obj = object(iterable.asObjectId());
        if (obj) {
            iter.keys = obj->getKeys();
            est += iter.keys.size() * sizeof(std::string);
        }
    } else if (iterable.isSetId()) {
        auto *setObj = set(iterable.asSetId());
        if (setObj) {
            for (const auto &[key, present] : *setObj) {
                if (present.isBool() && !present.asBool()) {
                    continue;
                }
                iter.keys.push_back(key);
            }
            est += iter.keys.size() * sizeof(std::string);
        }
    }

    iterators_[id] = std::move(iter);
    addHeapBytes(est);
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return IteratorRef{.id = id};
}

uint32_t GCHeap::createIterator(const Value &iterable) {
    IteratorRef ref = allocateIterator(iterable);
    return ref.id;
}

uint32_t GCHeap::registerEnumType(const std::string &name,
    const std::vector<std::string> &variants) {
    uint32_t id = static_cast<uint32_t>(enumTypes_.size());
    enumTypes_.push_back(EnumType{name, variants});
    return id;
}

EnumRef GCHeap::allocateEnum(uint32_t typeId, uint32_t tag, size_t payloadCount) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
const uint32_t id = next_enum_id_++;
    enums_[id] = {tag, std::vector<Value>(payloadCount, Value::makeNull())};
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return EnumRef{.id = id, .tag = tag, .typeId = typeId};
}

Value GCHeap::iteratorNext(uint32_t id) {
    auto *iter = iterator(id);
    if (!iter) {
        auto resultObj = allocateObject();
        auto *obj = object(resultObj.id);
        (*obj)["first"] = Value::makeNull();
        (*obj)["second"] = Value::makeNull();
        (*obj)["done"] = Value::makeBool(true);
        return Value::makeObjectId(resultObj.id);
    }

    // Reuse the iterator's result object across next() calls: allocate it
    // once on the first next(), then only overwrite its fields. The old
    // shape allocated a fresh heap object with three keyed map inserts on
    // every iteration - the dominant cost of range/string/array loops.
    // The result object is never script-visible (the compiled loop
    // destructures .first/.second into loop variables), so reuse is
    // unobservable. See the Iterator struct comment in GC.hpp for the GC
    // rooting and the measurement behind this.
    if (iter->result_id == UINT32_MAX) {
        auto resultObj = allocateObject();
        iter->result_id = resultObj.id;
        auto *obj = object(resultObj.id);
        obj->set("first", Value::makeNull());
        obj->set("second", Value::makeNull());
        obj->set("done", Value::makeBool(true));
    }
    // Recompute the id: the object table can rehash on allocateObject, but
    // ids are stable; fetch the object pointer AFTER any allocation below
    // (string/object paths allocate) so the pointer is never stale.
    auto result_id = iter->result_id;
    ObjectEntry *result_obj_ptr = object(result_id);

    bool done = false;
    Value first;
    Value second;

    if (iter->iterable.isArrayId()) {
        auto *arr = array(iter->iterable.asArrayId());
        if (!arr || iter->index >= arr->size()) {
            done = true;
            first = Value::makeNull();
            second = Value::makeNull();
        } else {
            first = Value::makeInt(iter->index);
            second = (*arr)[iter->index++];
        }
        } else if (iter->iterable.isStringValId()) {
            done = true;
            first = Value::makeNull();
            second = Value::makeNull();
        } else if (iter->iterable.isStringId()) {
            auto *s = string(iter->iterable.asStringId());
            if (!s || iter->index >= s->size()) {
                done = true;
                first = Value::makeNull();
                second = Value::makeNull();
            } else {
                size_t bytePos = iter->index;
                unsigned char c = static_cast<unsigned char>((*s)[bytePos]);
                size_t cpLen = 1;
                if (c < 0x80) { cpLen = 1; }
                else if ((c & 0xE0) == 0xC0) { cpLen = 2; }
                else if ((c & 0xF0) == 0xE0) { cpLen = 3; }
                else if ((c & 0xF8) == 0xF0) { cpLen = 4; }
                if (bytePos + cpLen > s->size()) { cpLen = 1; }
                std::string ch = s->substr(bytePos, cpLen);
                auto charStrRef = allocateString(std::move(ch));
                iter->codepoint_index++;
                iter->index = bytePos + cpLen;
                first = Value::makeInt(iter->codepoint_index - 1);
                second = Value::makeStringId(charStrRef.id);
            }
    } else if (iter->iterable.isObjectId()) {
        if (iter->index >= iter->keys.size()) {
            done = true;
            first = Value::makeNull();
            second = Value::makeNull();
        } else {
            auto key = iter->keys[iter->index];
            auto keyStrRef = allocateString(key);
            first = Value::makeStringId(keyStrRef.id);
            auto *obj = object(iter->iterable.asObjectId());
            if (obj) {
                auto *val = obj->get(key);
                second = val ? *val : Value::makeNull();
            } else {
                second = Value::makeNull();
            }
            iter->index++;
        }
    } else if (iter->iterable.isSetId()) {
        if (iter->index >= iter->keys.size()) {
            done = true;
            first = Value::makeNull();
            second = Value::makeNull();
        } else {
            auto key = iter->keys[iter->index++];
            try {
                first = Value::makeInt(std::stoll(key));
                second = first;
            } catch (...) {
                auto strRef = allocateString(key);
                first = Value::makeStringId(strRef.id);
                second = first;
            }
        }
    } else if (iter->iterable.isRangeId()) {
        auto *r = range(iter->iterable.asRangeId());
        if (!r) {
            done = true;
            first = Value::makeNull();
            second = Value::makeNull();
        } else {
            int64_t current = r->start + (iter->index * r->step);
            if ((r->step > 0 && current > r->end) || (r->step < 0 && current < r->end)) {
                done = true;
                first = Value::makeNull();
                second = Value::makeNull();
} else {
            first = Value::makeInt(current);
            second = Value::makeInt(current);
            iter->index++;
        }
        }
    } else {
        done = true;
        first = Value::makeNull();
        second = Value::makeNull();
    }

    // Overwrite the reused object's fields with set(), NOT operator[]:
    // set() bumps shape_version, which is what the JIT'd OBJECT_GET inline
    // cache keys on (obj_id, shape_version, key, gc_epoch). With operator[]
    // the shape stayed constant while the values changed, so the first
    // iteration's cached done=false was served on every later iteration and
    // the compiled for-in loop never exited (observed: tiered tier_heavy
    // hang, stack spinning in havel_vm_object_get_raw_ic's lookup). The
    // per-iteration shape bump makes the IC re-resolve - the allocation is
    // still gone, which was the dominant cost.
    result_obj_ptr = object(result_id);
    auto *obj = result_obj_ptr ? result_obj_ptr : [&] () -> ObjectEntry * {
        // The result object was collected or never allocated (should not
        // happen: markReference roots it from the iterator). Allocate a
        // fresh one rather than crash - correctness first.
        auto fresh = allocateObject();
        iter->result_id = fresh.id;
        auto *o = object(fresh.id);
        o->set("first", Value::makeNull());
        o->set("second", Value::makeNull());
        o->set("done", Value::makeBool(true));
        return o;
    }();
    obj->set("first", first);
    obj->set("second", second);
    obj->set("done", Value::makeBool(done));
    return Value::makeObjectId(iter->result_id);
}

void GCHeap::setAllocationBudget(size_t value) {
    allocation_budget_ = std::clamp(value, kMinAllocationBudget, kMaxAllocationBudget);
}

bool GCHeap::isCollectionInProgress() const {
    return gc_state_ != IncrementalState::Idle;
}

GCHeap::RuntimeClosure *GCHeap::closure(uint32_t id) {
  if (onOwnerThread()) {
    auto it = closures_.find(id);
    return it == closures_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = closures_.find(id);
  return it == closures_.end() ? nullptr : &it->second;
}

const GCHeap::RuntimeClosure *GCHeap::closure(uint32_t id) const {
  if (onOwnerThread()) {
    auto it = closures_.find(id);
    return it == closures_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = closures_.find(id);
  return it == closures_.end() ? nullptr : &it->second;
}

GCHeap::ArrayEntry *GCHeap::array(uint32_t id) {
  if (onOwnerThread()) {
    auto it = arrays_.find(id);
    return it == arrays_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = arrays_.find(id);
  return it == arrays_.end() ? nullptr : &it->second;
}

const GCHeap::ArrayEntry *GCHeap::array(uint32_t id) const {
  if (onOwnerThread()) {
    auto it = arrays_.find(id);
    return it == arrays_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = arrays_.find(id);
  return it == arrays_.end() ? nullptr : &it->second;
}

GCHeap::ObjectEntry *GCHeap::object(uint32_t id) {
  if (onOwnerThread()) {
    auto it = objects_.find(id);
    return it == objects_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = objects_.find(id);
  return it == objects_.end() ? nullptr : &it->second;
}

const GCHeap::ObjectEntry *GCHeap::object(uint32_t id) const {
  if (onOwnerThread()) {
    auto it = objects_.find(id);
    return it == objects_.end() ? nullptr : &it->second;
  }
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto it = objects_.find(id);
  return it == objects_.end() ? nullptr : &it->second;
}

std::unordered_map<std::string, Value> *GCHeap::set(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = sets_.find(id);
return it == sets_.end() ? nullptr : &it->second;
}

const std::unordered_map<std::string, Value> *GCHeap::set(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = sets_.find(id);
return it == sets_.end() ? nullptr : &it->second;
}

uint64_t GCHeap::setVersion(uint32_t id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = set_versions_.find(id);
    return it == set_versions_.end() ? 0 : it->second;
}

GCHeap::Range *GCHeap::range(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = ranges_.find(id);
return it == ranges_.end() ? nullptr : &it->second;
}

const GCHeap::Range *GCHeap::range(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = ranges_.find(id);
return it == ranges_.end() ? nullptr : &it->second;
}

GCHeap::Iterator *GCHeap::iterator(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = iterators_.find(id);
return it == iterators_.end() ? nullptr : &it->second;
}

const GCHeap::Iterator *GCHeap::iterator(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = iterators_.find(id);
return it == iterators_.end() ? nullptr : &it->second;
}

BoundMethodRef GCHeap::allocateBoundMethod(Value fn, Value self) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
size_t est = sizeof(BoundMethod);
    checkHeapLimit(est);
    const uint32_t id = next_bound_method_id_++;
    bound_methods_[id] = BoundMethod{fn, self};
    addHeapBytes(est);
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return BoundMethodRef{.id = id};
}

GCHeap::BoundMethod *GCHeap::boundMethod(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = bound_methods_.find(id);
return it == bound_methods_.end() ? nullptr : &it->second;
}

const GCHeap::BoundMethod *GCHeap::boundMethod(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = bound_methods_.find(id);
return it == bound_methods_.end() ? nullptr : &it->second;
}

GCHeap::ErrorObject *GCHeap::error(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = errors_.find(id);
return it == errors_.end() ? nullptr : &it->second;
}

const GCHeap::ErrorObject *GCHeap::error(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = errors_.find(id);
return it == errors_.end() ? nullptr : &it->second;
}

uint64_t GCHeap::pinExternalRoot(const Value &value) {
    const uint64_t id = next_external_root_id_++;
    size_t idx = id - 1;
    if (idx < external_roots_.size()) {
        external_roots_[idx] = value;
        external_roots_active_[idx] = true;
    } else {
        external_roots_.push_back(value);
        external_roots_active_.push_back(true);
    }
    return id;
}

bool GCHeap::unpinExternalRoot(uint64_t root_id) {
    if (root_id == 0) return false;
    size_t idx = root_id - 1;
    if (idx < external_roots_active_.size()) {
        bool was_active = external_roots_active_[idx];
        external_roots_active_[idx] = false;
        return was_active;
    }
    return false;
}

std::optional<Value> GCHeap::externalRoot(uint64_t root_id) const {
    if (root_id == 0) return std::nullopt;
    size_t idx = root_id - 1;
    if (idx < external_roots_.size() && external_roots_active_[idx]) {
        return external_roots_[idx];
    }
    return std::nullopt;
}

GCHeap::Stats GCHeap::stats() const {
    return Stats{
        .heap_size = approx_heap_bytes_.load(std::memory_order_relaxed),
        .object_count = cached_object_count_.load(std::memory_order_relaxed),
        .collections = collections_,
        .last_pause_ns = last_pause_ns_,
        .total_recovered = total_recovered_,
    };
}

void GCHeap::maybeCollectGarbage(
  const std::vector<Value> &stack_values,
  const std::vector<Value> &locals,
  const std::unordered_map<std::string, Value> &globals,
  const std::vector<uint32_t> &active_closure_ids,
  const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
  const std::vector<Value> &extra_roots) {

  if (allocations_since_last_ >= allocation_budget_) {
    collection_requested_ = true;
  }

    if (collection_requested_) {
        if (stop_the_world_) {
            collectGarbage(stack_values, locals, globals, active_closure_ids,
                           open_local_reader, extra_roots);
            collection_requested_ = false;
        } else if (gc_state_ == IncrementalState::Idle) {
            stepGarbageCollection(stack_values, locals, globals, active_closure_ids,
                                  open_local_reader, kDefaultWorkBudget, extra_roots);
        } else if (gc_state_ != IncrementalState::Idle) {
            root_stack_snapshot_ = stack_values;
            root_locals_snapshot_ = locals;
            root_closures_snapshot_ = active_closure_ids;
            root_extra_roots_snapshot_ = extra_roots;
            open_local_reader_snapshot_ = open_local_reader;
            if (gc_state_ == IncrementalState::Mark) {
                markRoots();
            }
        }
    }
}

void GCHeap::collectGarbage(
    const std::vector<Value> &stack_values,
    const std::vector<Value> &locals,
    const std::unordered_map<std::string, Value> &globals,
    const std::vector<uint32_t> &active_closure_ids,
    const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
    const std::vector<Value> &extra_roots) {

    startIncrementalCollection(stack_values, locals, globals, active_closure_ids, open_local_reader, extra_roots);

    // Complete marking first
    while (gc_state_ == IncrementalState::Mark) {
        size_t budget = std::numeric_limits<size_t>::max();
        markStep(budget);
    }

    // Then sweep everything
    while (gc_state_ != IncrementalState::Idle) {
        size_t budget = std::numeric_limits<size_t>::max();
        sweepStep(budget);
    }

    completeCollection();
}

void GCHeap::forceFullCollection(
    const std::vector<Value> &stack_values,
    const std::vector<Value> &locals,
    const std::unordered_map<std::string, Value> &globals,
    const std::vector<uint32_t> &active_closure_ids,
    const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
    const std::vector<Value> &extra_roots) {

  current_collection_full_ = true;
  collectGarbage(stack_values, locals, globals, active_closure_ids, open_local_reader, extra_roots);
}

void GCHeap::stepGarbageCollection(
    const std::vector<Value> &stack_values,
    const std::vector<Value> &locals,
    const std::unordered_map<std::string, Value> &globals,
    const std::vector<uint32_t> &active_closure_ids,
    const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
    size_t work_budget,
    const std::vector<Value> &extra_roots) {

    if (work_budget == 0) {
        return;
    }

    if (gc_state_ == IncrementalState::Idle) {
        if (!collection_requested_ && allocations_since_last_ < allocation_budget_) {
            return;
        }
        startIncrementalCollection(stack_values, locals, globals, active_closure_ids, open_local_reader, extra_roots);
    }

    const auto pause_start = std::chrono::steady_clock::now();

    size_t iterations = 0;
    while (work_budget > 0 && gc_state_ != IncrementalState::Idle &&
           iterations < kMaxIterationsPerStep) {
        if (gc_state_ == IncrementalState::Mark) {
            markStep(work_budget);
        } else {
            sweepStep(work_budget);
        }
        iterations++;
    }

    if (gc_state_ == IncrementalState::Idle) {
        completeCollection();
    }

    const auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - pause_start);
    last_pause_ns_ = static_cast<uint64_t>(elapsed_ns.count());
}

void GCHeap::startIncrementalCollection(
    const std::vector<Value> &stack_values,
    const std::vector<Value> &locals,
    const std::unordered_map<std::string, Value> &globals,
    const std::vector<uint32_t> &active_closure_ids,
    const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
    const std::vector<Value> &extra_roots) {

    root_stack_snapshot_ = stack_values;
    root_locals_snapshot_ = locals;
    root_globals_ptr_ = &globals;
    root_closures_snapshot_ = active_closure_ids;
    root_extra_roots_snapshot_ = extra_roots;
    open_local_reader_snapshot_ = open_local_reader;

mark_worklist_.clear();
    marked_arrays_.clear();
    marked_objects_.clear();
    marked_sets_.clear();
    marked_closures_.clear();
    marked_strings_.clear();
    marked_string_cursors_.clear();
    marked_iterators_.clear();
    marked_bound_methods_.clear();
    marked_ranges_.clear();
    marked_errors_.clear();
    marked_enums_.clear();
    marked_coroutines_.clear();
    marked_threads_.clear();
    marked_intervals_.clear();
    marked_timeouts_.clear();
    marked_channels_.clear();
  marked_waitgroups_.clear();

    recovered_in_cycle_ = 0;
    collection_requested_ = false;

  if (minor_collections_since_full_ >= full_collection_interval_) {
    current_collection_full_ = true;
  }

  gc_state_ = IncrementalState::Mark;
    markRoots();

    if (debugging::debug_gc)
        std::cerr << "[GC] Started " << (current_collection_full_ ? "full" : "minor")
                  << " collection (budget: " << allocation_budget_
                  << ", objects: " << (arrays_.size() + objects_.size() + sets_.size() + closures_.size())
                  << ")\n";
}

void GCHeap::markReference(const Value &value) {
    if (value.isArrayId()) {
        const uint32_t id = value.asArrayId();
        if (marked_arrays_.insert(id).second) {
            mark_worklist_.push_back(value);
        }
        return;
    }
    if (value.isObjectId()) {
        const uint32_t id = value.asObjectId();
        if (marked_objects_.insert(id).second) {
            mark_worklist_.push_back(value);
        }
        return;
    }
    if (value.isSetId()) {
        const uint32_t id = value.asSetId();
        if (marked_sets_.insert(id).second) {
            mark_worklist_.push_back(value);
        }
        return;
    }
    if (value.isClosureId()) {
        const uint32_t id = value.asClosureId();
        if (marked_closures_.insert(id).second) {
            mark_worklist_.push_back(value);
        }
        return;
    }
    if (value.isStringId()) {
        marked_strings_.insert(value.asStringId());
        return;
    }
    if (value.isStringCursorId()) {
        marked_string_cursors_.insert(value.asStringCursorId());
        // The cursor keeps a string_id; mark the referenced string through
        // the cursor. Without this, a live cursor's string (no other Value
        // reference - e.g. the chunk-literal a cursor was created from)
        // is swept in SweepStrings while the cursor survives in
        // SweepStringCursors, leaving the cursor's id dangling (observed:
        // cursor_current threw "string not found" after enough junk
        // allocations triggered a cycle).
        if (auto *cursor = stringCursor(value.asStringCursorId())) {
            marked_strings_.insert(cursor->string_id);
        }
        return;
    }
    if (value.isRangeId()) {
        marked_ranges_.insert(value.asRangeId());
        return;
    }
    if (value.isErrorId()) {
        marked_errors_.insert(value.asErrorId());
        if (auto *err = error(value.asErrorId()); err && !err->cause.isNull()) {
            markReference(err->cause);
        }
        return;
    }
    if (value.isIteratorId()) {
        marked_iterators_.insert(value.asIteratorId());
        // Trace the iterable - the object being iterated can be the only
        // reference keeping an array/object/string alive
        auto it = iterators_.find(value.asIteratorId());
        if (it != iterators_.end()) {
            markReference(it->second.iterable);
            // Trace the iterator's reused result object: between iterations
            // no stack slot holds it (the loop's result temp is overwritten
            // each round), so the iterator is its only root.
            if (it->second.result_id != UINT32_MAX) {
                markReference(Value::makeObjectId(it->second.result_id));
            }
        }
        return;
    }
    if (value.isBoundMethodId()) {
        marked_bound_methods_.insert(value.asBoundMethodId());
        auto it = bound_methods_.find(value.asBoundMethodId());
        if (it != bound_methods_.end()) {
            markReference(it->second.fn);
            markReference(it->second.self);
        }
        return;
    }
    if (value.isEnumId()) {
        marked_enums_.insert(value.asEnumId());
        auto it = enums_.find(value.asEnumId());
        if (it != enums_.end()) {
            for (const auto &entry : it->second.second) {
                markReference(entry);
            }
        }
        return;
    }
    if (value.isThreadId()) {
        marked_threads_.insert(value.asThreadId());
        return;
    }
    if (value.isIntervalId()) {
        marked_intervals_.insert(value.asIntervalId());
        return;
    }
    if (value.isTimeoutId()) {
        marked_timeouts_.insert(value.asTimeoutId());
        return;
    }
  if (value.isChannelId()) {
    marked_channels_.insert(value.asChannelId());
    // Trace buffered values in the channel - they are live references
    auto it = channels_.find(value.asChannelId());
    if (it != channels_.end()) {
      for (const auto &ch_val : it->second) {
        markReference(ch_val);
      }
    }
    return;
  }
  if (value.isWaitGroupId()) {
    marked_waitgroups_.insert(value.asWaitGroupId());
    return;
  }
    if (value.isCoroutineId()) {
        marked_coroutines_.insert(value.asCoroutineId());
        // Trace all Values inside the coroutine - stack, locals,
        // caller_stack locals/stack, and yield_values are all live
        // references that must prevent GC collection
        auto it = coroutines_.find(value.asCoroutineId());
        if (it != coroutines_.end()) {
            const Coroutine &co = it->second;
            for (const auto &v : co.stack) {
                markReference(v);
            }
            for (const auto &v : co.locals) {
                markReference(v);
            }
            for (const auto &cf : co.caller_stack) {
                for (const auto &v : cf.locals) {
                    markReference(v);
                }
                for (const auto &v : cf.stack) {
                    markReference(v);
                }
            }
            for (const auto &v : co.yield_values) {
                markReference(v);
            }
        }
        return;
    }
}

void GCHeap::markRoots() {
	for (const auto &value : root_stack_snapshot_) {
		markReference(value);
	}
	for (const auto &value : root_locals_snapshot_) {
		markReference(value);
	}
	if (root_globals_ptr_) {
        for (const auto &[_, value] : *root_globals_ptr_) {
            markReference(value);
        }
    }
    for (size_t i = 0; i < external_roots_.size(); i++) {
        if (external_roots_active_[i]) {
            markReference(external_roots_[i]);
        }
    }
    for (uint32_t closure_id : root_closures_snapshot_) {
        if (closure_id != 0) {
            markReference(Value::makeClosureId(closure_id));
        }
    }
    for (const auto &value : root_extra_roots_snapshot_) {
        markReference(value);
    }

    if (!current_collection_full_) {
        for (uint32_t id : old_arrays_) {
            markReference(Value::makeArrayId(id));
        }
        for (uint32_t id : old_objects_) {
            markReference(Value::makeObjectId(id));
        }
        for (uint32_t id : old_sets_) {
            markReference(Value::makeSetId(id));
        }
        for (uint32_t id : old_closures_) {
            markReference(Value::makeClosureId(id));
        }
        for (uint32_t id : old_strings_) {
            markReference(Value::makeStringId(id));
        }
    }
}

void GCHeap::markStep(size_t &work_budget) {
    while (work_budget > 0 && !mark_worklist_.empty()) {
        Value current = mark_worklist_.back();
        mark_worklist_.pop_back();
        work_budget--;

        if (current.isArrayId()) {
            auto it = arrays_.find(current.asArrayId());
            if (it == arrays_.end()) {
                continue;
            }
            for (const auto &entry : it->second) {
                markReference(entry);
            }
            continue;
        }
        if (current.isObjectId()) {
            auto it = objects_.find(current.asObjectId());
            if (it == objects_.end()) {
                continue;
            }
            for (const auto &[_, entry] : it->second.data) {
                markReference(entry);
            }
            continue;
        }
        if (current.isSetId()) {
            auto it = sets_.find(current.asSetId());
            if (it == sets_.end()) {
                continue;
            }
            for (const auto &[_, entry] : it->second) {
                markReference(entry);
            }
            continue;
        }
  if (current.isClosureId()) {
      auto it = closures_.find(current.asClosureId());
      if (it == closures_.end()) {
        continue;
      }
      for (const auto &cell : it->second.upvalues) {
        if (!cell) {
          continue;
        }
        if (cell->is_open) {
          uint32_t abs_index = cell->locals_base + cell->open_index;
          auto local_value = open_local_reader_snapshot_(abs_index);
          if (local_value.has_value()) {
            markReference(*local_value);
          }
        } else {
          markReference(cell->closed_value);
        }
      }
      if (it->second.module_globals) {
        for (const auto &[_, gv] : *it->second.module_globals) {
          markReference(gv);
        }
      }
      if (it->second.chunk) {
        for (const auto &func : it->second.chunk->getAllFunctions()) {
          for (const auto &constVal : func.constants) {
            markReference(constVal);
          }
        }
      }
      continue;
    }
    }

    if (mark_worklist_.empty()) {
        markRoots();
        if (mark_worklist_.empty()) {
            gc_state_ = IncrementalState::SweepArrays;
            snapshotSweepKeys();
        }
    }
}

void GCHeap::snapshotSweepKeys() {
    sweep_keys_.clear();
    sweep_index_ = 0;
    sweep_phase_ = gc_state_;
}

void GCHeap::sweepStep(size_t &work_budget) {
    auto sweep_container = [this, &work_budget](auto &container, auto &marked_set,
        auto &ages_map, auto &old_set, auto promote_fn) -> bool {
        if (sweep_index_ >= sweep_keys_.size()) {
            return true;
        }

        uint32_t id = sweep_keys_[sweep_index_++];
        work_budget--;

        auto it = container.find(id);
        if (it == container.end()) {
            return false;
        }

        const bool is_old = old_set.find(id) != old_set.end();
        const bool can_collect = current_collection_full_ || !is_old;

        if (can_collect && marked_set.find(id) == marked_set.end()) {
            container.erase(it);
            ages_map.erase(id);
            old_set.erase(id);
            recovered_in_cycle_++;
            cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
            subHeapBytes(64);
        } else if (!is_old) {
            promote_fn(id);
        }

        return false;
    };

  switch (gc_state_) {
  case IncrementalState::Idle:
    break;
  case IncrementalState::Mark:
    break;
  case IncrementalState::SweepArrays:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : arrays_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                auto it = arrays_.find(id);
                if (it == arrays_.end()) {
                    continue;
                }

                const bool is_old = old_arrays_.find(id) != old_arrays_.end();
                const bool can_collect = current_collection_full_ || !is_old;

      if (can_collect && marked_arrays_.find(id) == marked_arrays_.end()) {
        arrays_.erase(it);
        array_ages_.erase(id);
        old_arrays_.erase(id);
        cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
        subHeapBytes(64);
        recovered_in_cycle_++;
      } else if (!is_old) {
                    ageOrPromoteArray(id);
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepObjects;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepObjects:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : objects_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                auto it = objects_.find(id);
                if (it == objects_.end()) {
                    continue;
                }

                const bool is_old = old_objects_.find(id) != old_objects_.end();
                const bool can_collect = current_collection_full_ || !is_old;

    if (can_collect && marked_objects_.find(id) == marked_objects_.end()) {
      auto *obj = object(id);
      if (obj) {
        auto it = obj->find("op_destructor");
        if (it != obj->end() && (it->second.isFunctionObjId() || it->second.isClosureId() || it->second.isHostFuncId())) {
          finalizer_queue_.emplace_back(id, std::move(*obj));
        }
      }
      tombstones_[tombstone_head_] =
          ObjectTombstone{id, collections_,
                          static_cast<uint32_t>(it->second.size()), true};
      tombstone_head_ = (tombstone_head_ + 1) % kObjectTombstoneCap;
      objects_.erase(it);
      object_ages_.erase(id);
      old_objects_.erase(id);
      cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
      subHeapBytes(64);
      recovered_in_cycle_++;
    } else if (!is_old) {
      ageOrPromoteObject(id);
    }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepSets;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepSets:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : sets_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                auto it = sets_.find(id);
                if (it == sets_.end()) {
                    continue;
                }

                const bool is_old = old_sets_.find(id) != old_sets_.end();
                const bool can_collect = current_collection_full_ || !is_old;

      if (can_collect && marked_sets_.find(id) == marked_sets_.end()) {
        sets_.erase(it);
        set_ages_.erase(id);
        old_sets_.erase(id);
        cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
        subHeapBytes(64);
        recovered_in_cycle_++;
      } else if (!is_old) {
        ageOrPromoteSet(id);
      }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepClosures;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepClosures:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : closures_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                auto it = closures_.find(id);
                if (it == closures_.end()) {
                    continue;
                }

                const bool is_old = old_closures_.find(id) != old_closures_.end();
                const bool can_collect = current_collection_full_ || !is_old;

      if (can_collect && marked_closures_.find(id) == marked_closures_.end()) {
        closures_.erase(it);
        closure_ages_.erase(id);
        old_closures_.erase(id);
        cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
        subHeapBytes(64);
        recovered_in_cycle_++;
      } else if (!is_old) {
        ageOrPromoteClosure(id);
      }
    }
    if (sweep_index_ >= sweep_keys_.size()) {
      gc_state_ = IncrementalState::SweepStrings;
      sweep_index_ = 0;
    }
    break;

  case IncrementalState::SweepStrings:
        if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
            sweep_keys_.clear();
            for (const auto &kv : strings_) {
                sweep_keys_.push_back(kv.first);
            }
            sweep_index_ = 0;
            sweep_phase_ = gc_state_;
        }
        while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
            uint32_t id = sweep_keys_[sweep_index_++];
            work_budget--;

            auto it = strings_.find(id);
            if (it == strings_.end()) {
                continue;
            }

            const bool is_old = old_strings_.find(id) != old_strings_.end();
            const bool can_collect = current_collection_full_ || !is_old;

    if (can_collect && marked_strings_.find(id) == marked_strings_.end()) {
      strings_.erase(it);
      string_ages_.erase(id);
      old_strings_.erase(id);
      cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
      subHeapBytes(64);
      recovered_in_cycle_++;
    } else if (!is_old) {
      ageOrPromoteString(id);
    }
  }
  if (sweep_index_ >= sweep_keys_.size()) {
            gc_state_ = IncrementalState::SweepStringCursors;
            sweep_index_ = 0;
        }
        break;

  case IncrementalState::SweepStringCursors:
        if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
            sweep_keys_.clear();
            for (const auto &kv : string_cursors_) {
                sweep_keys_.push_back(kv.first);
            }
            sweep_index_ = 0;
            sweep_phase_ = gc_state_;
        }
        while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
            uint32_t id = sweep_keys_[sweep_index_++];
            work_budget--;

            auto it = string_cursors_.find(id);
            if (it == string_cursors_.end()) {
                continue;
            }

            const bool is_old = old_string_cursors_.find(id) != old_string_cursors_.end();
            const bool can_collect = current_collection_full_ || !is_old;

            if (can_collect && marked_string_cursors_.find(id) == marked_string_cursors_.end()) {
                string_cursors_.erase(it);
                old_string_cursors_.erase(id);
                cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
                subHeapBytes(64);
                recovered_in_cycle_++;
            } else if (!is_old) {
                // Age the string cursor (no ages map needed, just promote to old)
                old_string_cursors_.insert(id);
            }
        }
        if (sweep_index_ >= sweep_keys_.size()) {
            gc_state_ = IncrementalState::SweepIterators;
            sweep_index_ = 0;
        }
        break;

        case IncrementalState::SweepIterators:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : iterators_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_iterators_.find(id) == marked_iterators_.end()) {
                    iterators_.erase(id);
                    recovered_in_cycle_++;
                }
            }
        if (sweep_index_ >= sweep_keys_.size()) {
            gc_state_ = IncrementalState::SweepBoundMethods;
            sweep_index_ = 0;
        }
        break;

    case IncrementalState::SweepBoundMethods:
        if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
            sweep_keys_.clear();
            for (const auto &kv : bound_methods_) {
                sweep_keys_.push_back(kv.first);
            }
            sweep_index_ = 0;
            sweep_phase_ = gc_state_;
        }
        while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
            uint32_t id = sweep_keys_[sweep_index_++];
            work_budget--;

          if (marked_bound_methods_.find(id) == marked_bound_methods_.end()) {
            bound_methods_.erase(id);
            cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
            subHeapBytes(64);
            recovered_in_cycle_++;
          }
        }
        if (sweep_index_ >= sweep_keys_.size()) {
          gc_state_ = IncrementalState::SweepRanges;
          sweep_index_ = 0;
        }
        break;

    case IncrementalState::SweepRanges:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : ranges_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

          if (marked_ranges_.find(id) == marked_ranges_.end()) {
            ranges_.erase(id);
            cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
            subHeapBytes(64);
            recovered_in_cycle_++;
          }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepErrors;
                sweep_index_ = 0;
            }
        break;

      case IncrementalState::SweepErrors:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : errors_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_errors_.find(id) == marked_errors_.end()) {
                    errors_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
                    recovered_in_cycle_++;
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepEnums;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepEnums:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : enums_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_enums_.find(id) == marked_enums_.end()) {
                    enums_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
                    recovered_in_cycle_++;
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepCoroutines;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepCoroutines:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : coroutines_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_coroutines_.find(id) == marked_coroutines_.end()) {
                    if (auto *co = coroutine(id); co && co->state != Coroutine::Done) {
                        continue;
                    }
                    coroutines_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
                    recovered_in_cycle_++;
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepThreads;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepThreads:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : threads_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_threads_.find(id) == marked_threads_.end()) {
                    if (auto *t = thread(id); t && t->isRunning()) {
                        continue;
                    }
                    threads_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
                    recovered_in_cycle_++;
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepIntervals;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepIntervals:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : intervals_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

if (marked_intervals_.find(id) == marked_intervals_.end()) {
intervals_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
recovered_in_cycle_++;
              // Eagerly join the timer thread now: ~Interval() joins, and
              // doing it inside the sweep keeps the VM thread from blocking
              // on an unrelated later erase. Release the closure pin too.
              for (const auto &hook : interval_freed_hooks_) {
                hook(id);
              }
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepTimeouts;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepTimeouts:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : timeouts_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_timeouts_.find(id) == marked_timeouts_.end()) {
                    timeouts_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
                    recovered_in_cycle_++;
                    for (const auto &hook : timeout_freed_hooks_) {
                        hook(id);
                    }
                }
            }
            if (sweep_index_ >= sweep_keys_.size()) {
                gc_state_ = IncrementalState::SweepChannels;
                sweep_index_ = 0;
            }
            break;

        case IncrementalState::SweepChannels:
            if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
                sweep_keys_.clear();
                for (const auto &kv : channels_) {
                    sweep_keys_.push_back(kv.first);
                }
                sweep_index_ = 0;
                sweep_phase_ = gc_state_;
            }
            while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
                uint32_t id = sweep_keys_[sweep_index_++];
                work_budget--;

                if (marked_channels_.find(id) == marked_channels_.end()) {
                    channels_.erase(id);
            cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
            subHeapBytes(64);
                    recovered_in_cycle_++;
                }
            }
  if (sweep_index_ >= sweep_keys_.size()) {
    gc_state_ = IncrementalState::SweepWaitGroups;
    sweep_index_ = 0;
  }
  break;

case IncrementalState::SweepWaitGroups:
  if (sweep_index_ == 0 || sweep_phase_ != gc_state_) {
    sweep_keys_.clear();
    for (const auto &kv : waitgroups_) {
      sweep_keys_.push_back(kv.first);
    }
    sweep_index_ = 0;
    sweep_phase_ = gc_state_;
  }
  while (work_budget > 0 && sweep_index_ < sweep_keys_.size()) {
    uint32_t id = sweep_keys_[sweep_index_++];
    work_budget--;

    if (marked_waitgroups_.find(id) == marked_waitgroups_.end()) {
      waitgroups_.erase(id);
              cached_object_count_.fetch_sub(1, std::memory_order_relaxed);
              subHeapBytes(64);
      recovered_in_cycle_++;
    }
  }
if (sweep_index_ >= sweep_keys_.size()) {
gc_state_ = IncrementalState::Idle;
sweep_index_ = 0;
}
break;
}
}

void GCHeap::completeCollection() {
    const int64_t current_budget = static_cast<int64_t>(allocation_budget_);
  const int64_t recovered = static_cast<int64_t>(recovered_in_cycle_);
  size_t surviving = cached_object_count_.load(std::memory_order_relaxed);
  int64_t next_budget = static_cast<int64_t>(surviving) * 16;
  next_budget = std::clamp<int64_t>(next_budget,
    static_cast<int64_t>(kMinAllocationBudget),
    static_cast<int64_t>(kMaxAllocationBudget));

    allocation_budget_ = static_cast<size_t>(next_budget);
    allocations_since_last_ = 0;
    total_recovered_ += recovered_in_cycle_;
    collections_++;

    mark_worklist_.clear();
    marked_arrays_.clear();
    marked_objects_.clear();
    marked_sets_.clear();
    marked_closures_.clear();
    marked_strings_.clear();
    marked_string_cursors_.clear();
    marked_iterators_.clear();
    marked_bound_methods_.clear();
    marked_ranges_.clear();
    marked_errors_.clear();
    marked_enums_.clear();
    marked_coroutines_.clear();
    marked_threads_.clear();
    marked_intervals_.clear();
    marked_timeouts_.clear();
    marked_channels_.clear();
  marked_waitgroups_.clear();

    root_stack_snapshot_.clear();
    root_locals_snapshot_.clear();
    root_globals_ptr_ = nullptr;
    root_closures_snapshot_.clear();
    open_local_reader_snapshot_ = {};

    sweep_keys_.clear();
    sweep_index_ = 0;

    if (current_collection_full_) {
        minor_collections_since_full_ = 0;
        current_collection_full_ = false;
    } else {
        minor_collections_since_full_++;
    }
    if (current_collection_full_) {
        compactIfShrunk(arrays_, 4);
        compactIfShrunk(objects_, 4);
        compactIfShrunk(strings_, 4);
        compactIfShrunk(closures_, 4);
    }

    // Sweep FFI allocations
    havel::ffi::FFIMemory::sweep();

    if (debugging::debug_gc)
        std::cerr << "[GC] Collection complete: recovered " << recovered_in_cycle_
                  << " objects, new budget: " << allocation_budget_ << "\n";
}

void GCHeap::ageOrPromoteArray(uint32_t id) {
    auto &age = array_ages_[id];
    if (age < std::numeric_limits<uint8_t>::max()) {
        age++;
    }
    if (age >= promotion_age_threshold_) {
        old_arrays_.insert(id);
    }
}

void GCHeap::ageOrPromoteObject(uint32_t id) {
    auto &age = object_ages_[id];
    if (age < std::numeric_limits<uint8_t>::max()) {
        age++;
    }
    if (age >= promotion_age_threshold_) {
        old_objects_.insert(id);
    }
}

void GCHeap::ageOrPromoteSet(uint32_t id) {
    auto &age = set_ages_[id];
    if (age < std::numeric_limits<uint8_t>::max()) {
        age++;
    }
    if (age >= promotion_age_threshold_) {
        old_sets_.insert(id);
    }
}

void GCHeap::ageOrPromoteClosure(uint32_t id) {
    auto &age = closure_ages_[id];
    if (age < std::numeric_limits<uint8_t>::max()) {
        age++;
    }
    if (age >= promotion_age_threshold_) {
        old_closures_.insert(id);
    }
}

void GCHeap::ageOrPromoteString(uint32_t id) {
    auto &age = string_ages_[id];
    if (age < std::numeric_limits<uint8_t>::max()) {
        age++;
    }
    if (age >= promotion_age_threshold_) {
        old_strings_.insert(id);
    }
}

std::shared_ptr<GCHeap::UpvalueCell> GCHeap::createUpvalue(uint32_t index) {
    auto cell = std::make_shared<UpvalueCell>();
    cell->is_open = true;
    cell->open_index = index;
    return cell;
}

ThreadRef GCHeap::allocateThreadObj(std::shared_ptr<::havel::Thread> thread) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_thread_id_++;
    threads_.emplace(id, std::move(thread));
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return ThreadRef{.id = id};
}

IntervalRef GCHeap::allocateIntervalObj(std::shared_ptr<::havel::Interval> interval) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_interval_id_++;
    intervals_.emplace(id, std::move(interval));
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return IntervalRef{.id = id};
}

TimeoutRef GCHeap::allocateTimeoutObj(std::shared_ptr<::havel::Timeout> timeout) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_timeout_id_++;
    timeouts_.emplace(id, std::move(timeout));
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return TimeoutRef{.id = id};
}

ChannelRef GCHeap::allocateChannel() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_channel_id_++;
    channels_[id] = {};
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return ChannelRef{.id = id};
}

GCHeap::WaitGroupRef GCHeap::allocateWaitGroup() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_waitgroup_id_++;
    waitgroups_[id] = std::make_unique<WaitGroup>();
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return WaitGroupRef{.id = id};
}

uint32_t GCHeap::allocateThread() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_thread_id_++;
    threads_[id] = nullptr;
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return id;
}

uint32_t GCHeap::allocateInterval() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_interval_id_++;
    intervals_[id] = nullptr;
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return id;
}

uint32_t GCHeap::allocateTimeout() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_timeout_id_++;
    timeouts_[id] = nullptr;
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return id;
}

uint32_t GCHeap::allocateCoroutine(uint32_t function_index, uint32_t chunk_index) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const uint32_t id = next_coroutine_id_++;
    Coroutine co;
    co.function_index = function_index;
    co.chunk_index = chunk_index;
    co.ip = 0;
    co.state = Coroutine::Runnable;
    coroutines_[id] = std::move(co);
    cached_object_count_.fetch_add(1, std::memory_order_relaxed);
    return id;
}

::havel::Thread* GCHeap::thread(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = threads_.find(id);
return it == threads_.end() ? nullptr : it->second.get();
}

const ::havel::Thread* GCHeap::thread(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = threads_.find(id);
return it == threads_.end() ? nullptr : it->second.get();
}

::havel::Interval* GCHeap::interval(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = intervals_.find(id);
return it == intervals_.end() ? nullptr : it->second.get();
}

const ::havel::Interval* GCHeap::interval(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = intervals_.find(id);
return it == intervals_.end() ? nullptr : it->second.get();
}

::havel::Timeout* GCHeap::timeout(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = timeouts_.find(id);
return it == timeouts_.end() ? nullptr : it->second.get();
}

const ::havel::Timeout* GCHeap::timeout(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = timeouts_.find(id);
return it == timeouts_.end() ? nullptr : it->second.get();
}

GCHeap::Coroutine* GCHeap::coroutine(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = coroutines_.find(id);
return it == coroutines_.end() ? nullptr : &it->second;
}

const GCHeap::Coroutine* GCHeap::coroutine(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = coroutines_.find(id);
return it == coroutines_.end() ? nullptr : &it->second;
}

GCHeap::WaitGroup* GCHeap::waitgroup(uint32_t id) {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = waitgroups_.find(id);
return it == waitgroups_.end() ? nullptr : it->second.get();
}

const GCHeap::WaitGroup* GCHeap::waitgroup(uint32_t id) const {
std::lock_guard<std::recursive_mutex> lock(mutex_);
auto it = waitgroups_.find(id);
return it == waitgroups_.end() ? nullptr : it->second.get();
}

std::vector<std::pair<uint32_t, GCHeap::ObjectEntry>> GCHeap::drainFinalizers() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto result = std::move(finalizer_queue_);
    finalizer_queue_.clear();
    return result;
}

std::vector<std::pair<uint32_t, GCHeap::ObjectEntry>> GCHeap::drainFinalizerQueue() {
    return drainFinalizers();
}

void GCHeap::writeBarrier(const Value &obj, const Value &field) {
    if (gc_state_ == IncrementalState::Idle) return;
    markReference(obj);
    markReference(field);
}

void GCHeap::writeArrayBarrier(const std::vector<Value> &array, const Value &element) {
    if (gc_state_ == IncrementalState::Idle) return;
    for (const auto &v : array) markReference(v);
    markReference(element);
}

void GCHeap::writeObjectBarrier(const std::unordered_map<std::string, Value> &obj, const std::string &key, const Value &value) {
    if (gc_state_ == IncrementalState::Idle) return;
    for (const auto &[k, v] : obj) markReference(v);
    markReference(value);
}

void GCHeap::writeSetBarrier(const std::unordered_map<std::string, Value> &set, const std::string &key, const Value &value) {
    if (gc_state_ == IncrementalState::Idle) return;
    for (const auto &[k, v] : set) markReference(v);
    markReference(value);
}

}
