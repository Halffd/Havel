#include "havel-lang/common/Export.hpp"
#pragma once

#include "../../runtime/concurrency/Thread.hpp"
#include "../core/BytecodeIR.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace havel::compiler {

class BytecodeChunk;

class HAVEL_EXPORT GCHeap {
public:
  friend class VM;
  struct Stats {
    uint64_t heap_size = 0;
    uint64_t object_count = 0;
    uint64_t collections = 0;
    uint64_t last_pause_ns = 0;
    uint64_t total_recovered = 0;
  };

  struct UpvalueCell {
    bool is_open = false;
    uint32_t open_index = 0;
    uint32_t locals_base = 0;
    Value closed_value = nullptr;

    Value get() const { return is_open ? nullptr : closed_value; }
    void set(Value value) { closed_value = value; }
    void close(Value value = nullptr) {
      // Idempotent: the FIRST close wins. A cell can be closed twice when a
      // goroutine spawn closes its captured cells at spawn time (their abs
      // region belongs to the spawning frame), and the spawning frame's
      // later return runs closeFrameUpvalues over the same region - whose
      // slots may since have been reused by other goroutine frames (the VM
      // locals array is shared, and goroutines start with locals_base 0).
      // Overwriting here would replace the captured value with unrelated
      // data (e.g. a loop counter), so keep the original capture.
      if (!is_open) {
        return;
      }
      closed_value = value;
      is_open = false;
    }
    bool isClosed() const { return !is_open; }
  };

  struct RuntimeClosure {
    uint32_t function_index = 0;
    uint32_t chunk_index = 0;
    const BytecodeChunk *chunk = nullptr; // raw pointer for fast execution path
    std::shared_ptr<BytecodeChunk> chunk_ref; // strong ref keeping chunk alive
    std::shared_ptr<std::unordered_map<std::string, Value>> module_globals;
    std::vector<std::shared_ptr<UpvalueCell>> upvalues;
  };

  struct ObjectEntry {
    std::unordered_map<std::string, Value> data;
    std::vector<std::string> insertionOrder;
    bool sorted = true;
    std::atomic<uint64_t> shape_version{1};

    ObjectEntry() = default;
    ObjectEntry(ObjectEntry &&o) noexcept
        : data(std::move(o.data)), insertionOrder(std::move(o.insertionOrder)),
          sorted(o.sorted),
          shape_version(o.shape_version.load(std::memory_order_relaxed)) {}
    ObjectEntry &operator=(ObjectEntry &&o) noexcept {
      if (this != &o) {
        data = std::move(o.data);
        insertionOrder = std::move(o.insertionOrder);
        sorted = o.sorted;
        shape_version.store(o.shape_version.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
      }
      return *this;
    }
    ObjectEntry(const ObjectEntry &) = delete;
    ObjectEntry &operator=(const ObjectEntry &) = delete;

    Value *get(const std::string &key) {
      auto it = data.find(key);
      if (it != data.end())
        return &it->second;
      return nullptr;
    }
    const Value *get(const std::string &key) const {
      auto it = data.find(key);
      if (it != data.end())
        return &it->second;
      return nullptr;
    }

    void set(const std::string &key, Value value) {
      auto [it, inserted] = data.insert_or_assign(key, std::move(value));
      if (inserted) {
        insertionOrder.push_back(key);
      }
      shape_version.fetch_add(1, std::memory_order_relaxed);
    }

    Value &operator[](const std::string &key) {
      auto [it, inserted] = data.try_emplace(key);
      if (inserted) {
        insertionOrder.push_back(key);
      }
      return it->second;
    }

    auto begin() { return data.begin(); }
    auto end() { return data.end(); }
    auto begin() const { return data.begin(); }
    auto end() const { return data.end(); }

    auto find(const std::string &key) { return data.find(key); }
    auto find(const std::string &key) const { return data.find(key); }
    size_t size() const { return data.size(); }
    size_t erase(const std::string &key) {
      auto it = std::find(insertionOrder.begin(), insertionOrder.end(), key);
      if (it != insertionOrder.end()) {
        std::swap(*it, insertionOrder.back());
        insertionOrder.pop_back();
      }
      auto erased = data.erase(key);
      if (erased > 0) {
        shape_version.fetch_add(1, std::memory_order_relaxed);
      }
      return erased;
    }

    std::vector<std::string> getKeys() const {
      if (sorted) {
        std::vector<std::string> keys;
        for (const auto &[k, _] : data)
          keys.push_back(k);
        std::sort(keys.begin(), keys.end());
        return keys;
      }
      return insertionOrder;
    }
  };

  struct ArrayEntry {
    std::vector<Value> data;
    bool frozen = false;
    std::atomic<uint64_t> version{1};

    ArrayEntry() = default;
    ArrayEntry(const ArrayEntry &o)
        : data(o.data), frozen(o.frozen),
          version(o.version.load(std::memory_order_relaxed)) {}
    ArrayEntry &operator=(const ArrayEntry &o) {
      if (this != &o) {
        data = o.data;
        frozen = o.frozen;
        version.store(o.version.load(std::memory_order_relaxed),
                      std::memory_order_relaxed);
      }
      return *this;
    }

    void push_back(const Value &v) {
      if (!frozen)
        data.push_back(v);
    }
    void pop_back() {
      if (!frozen)
        data.pop_back();
    }
    Value &back() { return data.back(); }
    const Value &back() const { return data.back(); }
    Value &front() { return data.front(); }
    const Value &front() const { return data.front(); }
    size_t size() const { return data.size(); }
    bool empty() const { return data.empty(); }
    void clear() {
      if (!frozen)
        data.clear();
    }
    Value &operator[](size_t i) { return data[i]; }
    const Value &operator[](size_t i) const { return data[i]; }
    auto begin() { return data.begin(); }
    auto end() { return data.end(); }
    auto begin() const { return data.begin(); }
    auto end() const { return data.end(); }
    auto rbegin() { return data.rbegin(); }
    auto rend() { return data.rend(); }
    auto rbegin() const { return data.rbegin(); }
    auto rend() const { return data.rend(); }
    void reserve(size_t n) { data.reserve(n); }
    void resize(size_t n) {
      if (!frozen)
        data.resize(n);
    }
    void resize(size_t n, const Value &val) {
      if (!frozen)
        data.resize(n, val);
    }
    void insert(typename std::vector<Value>::iterator pos, const Value &v) {
      if (!frozen)
        data.insert(pos, v);
    }
    void insert(typename std::vector<Value>::iterator pos,
                typename std::vector<Value>::iterator first,
                typename std::vector<Value>::iterator last) {
      if (!frozen)
        data.insert(pos, first, last);
    }
    template <typename Iter>
    void insert(typename std::vector<Value>::iterator pos, Iter first,
                Iter last) {
      if (!frozen)
        data.insert(pos, first, last);
    }
    void erase(typename std::vector<Value>::iterator pos) {
      if (!frozen)
        data.erase(pos);
    }
    void assign(typename std::vector<Value>::iterator first,
                typename std::vector<Value>::iterator last) {
      if (!frozen)
        data.assign(first, last);
    }
  };

  struct Iterator {
    Value iterable;
    size_t index = 0;
    size_t codepoint_index = 0;
    std::vector<std::string> keys;
    // The iterator-result object ({first, second, done}) this iterator
    // reuses across next() calls. ITER_NEXT used to allocate a fresh heap
    // object with three keyed map writes on EVERY iteration - the dominant
    // cost of range/string/array loops (measured: tiered for-in 3.05s user
    // vs 0.18s for an identical while-counter loop with no ITER opcodes;
    // ~2M heap allocations per bench run). The result object is never
    // script-visible: the compiled loop destructures into .first/.second
    // VALUES and the temp holding the object id has no script-visible name,
    // so reuse is unobservable. UINT32_MAX = not allocated yet (first
    // next() allocates it once). Traced from markReference like the
    // iterable, so it stays a GC root while the iterator lives - between
    // iterations no stack slot holds it.
    uint32_t result_id = UINT32_MAX;
  };

  struct BoundMethod {
    Value fn;
    Value self;
  };

  struct Range {
    int64_t start = 0;
    int64_t end = 0;
    int64_t step = 1;
  };

  struct EnumType {
    std::string name;
    std::vector<std::string> variantNames;
  };

  struct ErrorObject {
    std::string errorType;
    std::string message;
    std::string stackTrace;
    uint32_t line = 0;
    uint32_t column = 0;
    Value cause;

    ErrorObject() = default;
    ErrorObject(const std::string &type, const std::string &msg,
                const std::string &trace = "", uint32_t ln = 0,
                uint32_t col = 0)
        : errorType(type), message(msg), stackTrace(trace), line(ln),
          column(col), cause(nullptr) {}
  };

  struct CallerFrame {
    uint32_t coroutine_id = UINT32_MAX;
    size_t frame_count = 0;
    uint32_t ip = 0;
    std::vector<Value> locals;
    std::vector<Value> stack;
  };

  struct Coroutine {
    enum State { Runnable, Waiting, Done };

    uint32_t function_index = 0;
    uint32_t chunk_index = 0;
    const BytecodeChunk *chunk = nullptr;
    uint32_t ip = 0;
    uint32_t closure_id = 0;
    std::vector<Value> stack;
    std::vector<Value> locals;
    std::vector<CallerFrame> caller_stack;
    State state = Runnable;
    std::vector<Value> yield_values;
    size_t parent_locals_size = 0;
    std::chrono::steady_clock::time_point resume_at_time{};

    Coroutine() = default;
  };

  struct WaitGroup {
    std::atomic<int64_t> counter{0};
    std::mutex mutex;
    std::condition_variable cv;
  };

  struct StringCursorRef {
    uint32_t id = 0;
  };

  struct StringCursor {
    uint32_t string_id = 0;
    size_t byte_pos = 0;
    int64_t codepoint_index = 0;
  };

  void reset();

  // Stop the timer threads owned by this heap.
  //
  // The interval/timeout worker threads capture the VM and push events
  // into its event queue. A worker still ticking when the VM - or the
  // queue's owner - goes away reads freed memory. The heap owns the
  // Interval/Timeout objects (shared_ptr), so their destructors join the
  // worker threads, but that only happens when the heap is reset or
  // swept - not necessarily before the VM is destroyed.
  //
  // Stop them explicitly: stop() joins the worker thread and is
  // idempotent, so calling it twice is harmless.
  void stopAllIntervals();
  void stopAllTimeouts();

  ClosureRef allocateClosure(RuntimeClosure closure);
  StringRef allocateString(std::string value);
  std::string *string(uint32_t id);
  const std::string *string(uint32_t id) const;
  std::shared_ptr<UpvalueCell> createUpvalue(uint32_t index);

  ArrayRef allocateArray();
  ObjectRef allocateObject(bool sorted = false);
  SetRef allocateSet();
  RangeRef allocateRange(int64_t start, int64_t end, int64_t step);
  ErrorRef allocateError(const std::string &errorType,
                         const std::string &message,
                         const std::string &stackTrace = "", uint32_t line = 0,
                         uint32_t column = 0);

  uint32_t registerEnumType(const std::string &name,
                            const std::vector<std::string> &variants);
  EnumRef allocateEnum(uint32_t typeId, uint32_t tag, size_t payloadCount);

  uint32_t enumTag(uint32_t id) const {
    auto it = enums_.find(id);
    if (it == enums_.end())
      return 0;
    return it->second.first;
  }
  const std::vector<Value> *enumPayloads(uint32_t id) const {
    auto it = enums_.find(id);
    if (it == enums_.end())
      return nullptr;
    return &it->second.second;
  }
  std::vector<Value> *enumPayloadsMut(uint32_t id) {
    auto it = enums_.find(id);
    if (it == enums_.end())
      return nullptr;
    return &it->second.second;
  }

  IteratorRef allocateIterator(const Value &iterable);
  BoundMethodRef allocateBoundMethod(Value fn, Value self);

  ThreadRef allocateThreadObj(std::shared_ptr<::havel::Thread> thread);
  IntervalRef allocateIntervalObj(std::shared_ptr<::havel::Interval> interval);
  TimeoutRef allocateTimeoutObj(std::shared_ptr<::havel::Timeout> timeout);
  ChannelRef allocateChannel();

  using WaitGroupRef = ChannelRef; // reuse {id} pattern
  WaitGroupRef allocateWaitGroup();

  StringCursorRef allocateStringCursor(uint32_t string_id);
  StringCursor *stringCursor(uint32_t id);
  const StringCursor *stringCursor(uint32_t id) const;

  uint32_t allocateThread();
  uint32_t allocateInterval();
  uint32_t allocateTimeout();

  uint32_t allocateCoroutine(uint32_t function_index, uint32_t chunk_index);

  RuntimeClosure *closure(uint32_t id);
  const RuntimeClosure *closure(uint32_t id) const;
  ArrayEntry *array(uint32_t id);
  const ArrayEntry *array(uint32_t id) const;
  ObjectEntry *object(uint32_t id);
  const ObjectEntry *object(uint32_t id) const;
  std::unordered_map<std::string, Value> *set(uint32_t id);
  const std::unordered_map<std::string, Value> *set(uint32_t id) const;
  uint64_t setVersion(uint32_t id) const;
  void bumpSetVersion(uint32_t id);
  uint64_t arrayVersion(uint32_t id) const;
  void bumpArrayVersion(uint32_t id);
  Range *range(uint32_t id);
  const Range *range(uint32_t id) const;
  Iterator *iterator(uint32_t id);
  const Iterator *iterator(uint32_t id) const;
  BoundMethod *boundMethod(uint32_t id);
  const BoundMethod *boundMethod(uint32_t id) const;

  ::havel::Thread *thread(uint32_t id);
  const ::havel::Thread *thread(uint32_t id) const;
  ::havel::Interval *interval(uint32_t id);
  const ::havel::Interval *interval(uint32_t id) const;
  ::havel::Timeout *timeout(uint32_t id);
  const ::havel::Timeout *timeout(uint32_t id) const;

  Coroutine *coroutine(uint32_t id);
  const Coroutine *coroutine(uint32_t id) const;

  WaitGroup *waitgroup(uint32_t id);
  const WaitGroup *waitgroup(uint32_t id) const;

  ErrorObject *error(uint32_t id);
  const ErrorObject *error(uint32_t id) const;

  uint32_t createIterator(const Value &iterable);
  Value iteratorNext(uint32_t id);

  void setAllocationBudget(size_t value);
  size_t allocationBudget() const { return allocation_budget_; }
  void setHeapMaxBytes(uint64_t value) { heap_max_bytes_ = value; }
  uint64_t heapMaxBytes() const { return heap_max_bytes_; }
  void setFullCollectionInterval(size_t interval) {
    full_collection_interval_ = interval;
  }
  size_t fullCollectionInterval() const { return full_collection_interval_; }
  void setPromotionAgeThreshold(uint8_t age) { promotion_age_threshold_ = age; }

  // Profiler feed (TODO #26): an optional sink receiving one relaxed
  // atomic increment per allocation. The sink must outlive the heap.
  void setAllocationCounter(std::atomic<uint64_t> *sink) {
    allocation_counter_ = sink;
  }
  uint8_t promotionAgeThreshold() const { return promotion_age_threshold_; }
  uint64_t approxHeapBytes() const {
    return approx_heap_bytes_.load(std::memory_order_relaxed);
  }
  // Total allocations since VM start (profiler feed, TODO #26).
  uint64_t totalAllocations() const {
    return total_allocations_.load(std::memory_order_relaxed);
  }

  // GC epoch for identity-sensitive caches outside the heap (the JIT's
  // inline caches in JitRuntimeBridges): heap object ids are RECYCLED
  // after a sweep, so a cache keyed on (obj_id, shape_version, key)
  // survives an id reuse and serves the dead object's stale entry.
  // Bumped once per completed collection; caches fold it into their key
  // to self-invalidate across GC cycles.
  uint64_t gcEpoch() const { return collections_; }

  // Tombstones of recently swept objects. "OBJECT_GET unknown object id"
  // is otherwise unactionable: the id carries no information about what
  // died or when. The ring records the last 2048 frees so the error can
  // name the epoch and shape of the dead object (or prove the id was
  // never allocated here).
  struct ObjectTombstone {
    uint32_t id = 0;
    uint64_t epoch = 0;
    uint32_t fields = 0;
    // Explicit occupancy marker: the first collection has epoch 0, so the
    // epoch cannot double as the "slot is set" sentinel.
    bool occupied = false;
  };
  std::optional<ObjectTombstone> objectTombstone(uint32_t id) const {
    for (const auto &t : tombstones_) {
      if (t.occupied && t.id == id)
        return t;
    }
    return std::nullopt;
  }
  static constexpr size_t kObjectTombstoneCap = 2048;
  uint64_t cachedObjectCount() const {
    return cached_object_count_.load(std::memory_order_relaxed);
  }
  size_t oldArrayCount() const { return old_arrays_.size(); }
  size_t oldObjectCount() const { return old_objects_.size(); }
  size_t oldClosureCount() const { return old_closures_.size(); }
  bool arrayExists(uint32_t id) const {
    return arrays_.find(id) != arrays_.end();
  }
  bool objectExists(uint32_t id) const {
    return objects_.find(id) != objects_.end();
  }
  bool closureExists(uint32_t id) const {
    return closures_.find(id) != closures_.end();
  }
  bool setExists(uint32_t id) const { return sets_.find(id) != sets_.end(); }
  bool isMarkedArray(uint32_t id) const {
    return marked_arrays_.find(id) != marked_arrays_.end();
  }
  bool isMarkedObject(uint32_t id) const {
    return marked_objects_.find(id) != marked_objects_.end();
  }
  bool isMarkedClosure(uint32_t id) const {
    return marked_closures_.find(id) != marked_closures_.end();
  }
  const auto &closures() const { return closures_; }
  bool isCollectionInProgress() const;

  uint64_t pinExternalRoot(const Value &value);

  // Called when the sweep collects an interval/timeout the script no longer
  // references. The heap does not own the closure pins (those live in the VM's
  // captured-closure maps), so the VM registers a hook here: without it a
  // fire-and-forget timer whose handle is dropped leaks one external root per
  // timer, forever, and every GC cycle pays to mark them all.
  // A vector, not a slot: the VM and the concurrency bridge each keep their own
  // captured-closure maps, so one overwriting the other would resurrect the
  // leak for whichever registered second.
  using TimerFreedHook = std::function<void(uint32_t id)>;
  void addIntervalFreedHook(TimerFreedHook hook) { interval_freed_hooks_.push_back(std::move(hook)); }
  void addTimeoutFreedHook(TimerFreedHook hook) { timeout_freed_hooks_.push_back(std::move(hook)); }
  bool unpinExternalRoot(uint64_t root_id);
  std::optional<Value> externalRoot(uint64_t root_id) const;
  // Shutdown diagnostics: visit every still-pinned root so the "N external
  // roots still pinned" warning can name WHAT leaked instead of just counting.
  void forEachExternalRoot(const std::function<void(uint64_t, const Value &)> &fn) const {
    for (size_t i = 0; i < external_roots_active_.size(); ++i)
      if (external_roots_active_[i])
        fn(static_cast<uint64_t>(i + 1), external_roots_[i]);
  }
  size_t externalRootCount() const {
    return std::count(external_roots_active_.begin(),
                      external_roots_active_.end(), true);
  }
  Stats stats() const;

  void setStopTheWorldMode(bool v) { stop_the_world_ = v; }
  bool isStopTheWorld() const { return stop_the_world_; }
  void maybeCollectGarbage(
      const std::vector<Value> &stack_values,
      const std::vector<Value> &locals,
      const std::unordered_map<std::string, Value> &globals,
      const std::vector<uint32_t> &active_closure_ids,
      const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
      const std::vector<Value> &extra_roots = {});

  // Cheap probe: will maybeCollectGarbage do any work with the current
  // allocation counters? Callers that build expensive root snapshots
  // (VM::maybeCollectGarbage copies the whole operand stack, globals,
  // closure table and scheduler roots) check this first and skip the
  // snapshot when false. Evaluates the same condition the collection
  // gate uses (budget exceeded OR an external collection request).
  // Single-threaded with the allocation path (both VM thread).
  bool shouldMaybeCollect() const {
    return collection_requested_ ||
           allocations_since_last_ >= allocation_budget_;
  }

  void abortIncrementalCollection() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    gc_state_ = IncrementalState::Idle;
    mark_worklist_.clear();
    marked_arrays_.clear();
    marked_objects_.clear();
    marked_sets_.clear();
    marked_closures_.clear();
    marked_strings_.clear();
    marked_ranges_.clear();
    marked_errors_.clear();
    marked_enums_.clear();
    marked_iterators_.clear();
    marked_bound_methods_.clear();
    sweep_keys_.clear();
    sweep_index_ = 0;
    sweep_phase_ = IncrementalState::Idle;
    collection_requested_ = false;
  }

  void collectGarbage(
      const std::vector<Value> &stack_values, const std::vector<Value> &locals,
      const std::unordered_map<std::string, Value> &globals,
      const std::vector<uint32_t> &active_closure_ids,
      const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
      const std::vector<Value> &extra_roots = {});

  void stepGarbageCollection(
      const std::vector<Value> &stack_values, const std::vector<Value> &locals,
      const std::unordered_map<std::string, Value> &globals,
      const std::vector<uint32_t> &active_closure_ids,
      const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
      size_t work_budget = 128, const std::vector<Value> &extra_roots = {});

  void forceFullCollection(
      const std::vector<Value> &stack_values, const std::vector<Value> &locals,
      const std::unordered_map<std::string, Value> &globals,
      const std::vector<uint32_t> &active_closure_ids,
      const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
      const std::vector<Value> &extra_roots = {});

  void startIncrementalCollection(
      const std::vector<Value> &stack_values, const std::vector<Value> &locals,
      const std::unordered_map<std::string, Value> &globals,
      const std::vector<uint32_t> &active_closure_ids,
      const std::function<std::optional<Value>(uint32_t)> &open_local_reader,
      const std::vector<Value> &extra_roots = {});

  std::vector<std::pair<uint32_t, ObjectEntry>> drainFinalizers();

  // JIT write-barrier entry (havel_gc_write_barrier): mirrors the
  // interpreter's store-site barrier (heap_.writeBarrier(makeNull(), v)).
  // Public so the Runtime-ABI bridge can reach it without friend status.
  void writeBarrierPublic(const Value &obj, const Value &field) {
    writeBarrier(obj, field);
  }

private:
  enum class Generation : uint8_t {
    Young,
    Old,
  };

  enum class IncrementalState : uint8_t {
    Idle,
    Mark,
    SweepArrays,
    SweepObjects,
    SweepSets,
    SweepClosures,
    SweepStrings,
    SweepStringCursors,
    SweepIterators,
    SweepBoundMethods,
    SweepRanges,
    SweepErrors,
    SweepEnums,
    SweepCoroutines,
    SweepThreads,
    SweepIntervals,
    SweepTimeouts,
    SweepChannels,
    SweepWaitGroups,
  };

  void markValue(const Value &value,
                 std::unordered_set<uint32_t> &marked_arrays,
                 std::unordered_set<uint32_t> &marked_objects,
                 std::unordered_set<uint32_t> &marked_sets,
                 std::unordered_set<uint32_t> &marked_closures,
                 const std::function<std::optional<Value>(uint32_t)>
                     &open_local_reader) const;
  void markReference(const Value &value);
  void markRoots();
  void markStep(size_t &work_budget);
  void sweepStep(size_t &work_budget);
  void completeCollection();

  void writeBarrier(const Value &obj, const Value &field);
  void writeArrayBarrier(const std::vector<Value> &array, const Value &element);
  void writeObjectBarrier(const std::unordered_map<std::string, Value> &obj,
                          const std::string &key, const Value &value);
  void writeSetBarrier(const std::unordered_map<std::string, Value> &set,
                       const std::string &key, const Value &value);
  void ageOrPromoteArray(uint32_t id);
  void ageOrPromoteObject(uint32_t id);
  void ageOrPromoteSet(uint32_t id);
  void ageOrPromoteClosure(uint32_t id);
  void ageOrPromoteString(uint32_t id);

  void checkHeapLimit(size_t extra_bytes);
  void addHeapBytes(size_t bytes);
  void subHeapBytes(size_t bytes);

  void snapshotSweepKeys();

  std::unordered_map<uint32_t, RuntimeClosure> closures_;
  std::unordered_map<uint32_t, std::string> strings_;
  std::unordered_map<uint32_t, ArrayEntry> arrays_;
  std::unordered_map<uint32_t, ObjectEntry> objects_;
  std::array<ObjectTombstone, kObjectTombstoneCap> tombstones_{};
  size_t tombstone_head_ = 0;
  std::unordered_map<uint32_t, std::unordered_map<std::string, Value>> sets_;
  std::unordered_map<uint32_t, uint64_t> set_versions_;
  std::unordered_map<uint32_t, Range> ranges_;
  std::unordered_map<uint32_t, ErrorObject> errors_;
  std::unordered_map<uint32_t, std::pair<uint32_t, std::vector<Value>>> enums_;
  std::unordered_map<uint32_t, Iterator> iterators_;
  std::unordered_map<uint32_t, BoundMethod> bound_methods_;

  std::unordered_map<uint32_t, std::shared_ptr<::havel::Thread>> threads_;
  std::vector<TimerFreedHook> interval_freed_hooks_;
  std::vector<TimerFreedHook> timeout_freed_hooks_;
  std::unordered_map<uint32_t, std::shared_ptr<::havel::Interval>> intervals_;
  std::unordered_map<uint32_t, std::shared_ptr<::havel::Timeout>> timeouts_;
  std::unordered_map<uint32_t, std::vector<Value>> channels_;
  std::unordered_map<uint32_t, std::unique_ptr<WaitGroup>> waitgroups_;

  std::unordered_map<uint32_t, Coroutine> coroutines_;

  std::unordered_map<uint32_t, StringCursor> string_cursors_;
  uint32_t next_string_cursor_id_ = 1;

  std::vector<EnumType> enumTypes_;

  uint32_t next_closure_id_ = 1;
  uint32_t next_string_id_ = 1;
  uint32_t next_array_id_ = 1;
  uint32_t next_object_id_ = 1;
  uint32_t next_set_id_ = 1;
  uint32_t next_range_id_ = 1;
  uint32_t next_error_id_ = 1;
  uint32_t next_enum_id_ = 1;
  uint32_t next_iterator_id_ = 1;
  uint32_t next_bound_method_id_ = 1;
  uint32_t next_thread_id_ = 1;
  uint32_t next_interval_id_ = 1;
  uint32_t next_timeout_id_ = 1;
  uint32_t next_channel_id_ = 1;
  uint32_t next_waitgroup_id_ = 1;
  uint32_t next_coroutine_id_ = 1;

  size_t allocation_budget_ = 8192;
  size_t allocations_since_last_ = 0;
  size_t recovered_in_cycle_ = 0;
  uint64_t heap_max_bytes_ = 4ULL * 1024 * 1024 * 1024;
  std::atomic<uint64_t> approx_heap_bytes_{0};
  std::atomic<uint64_t> total_allocations_{0}; // profiler feed (TODO #26)
  std::atomic<uint64_t> *allocation_counter_ =
      nullptr; // optional profiler sink
  std::atomic<uint64_t> cached_object_count_{0};

  std::vector<Value> external_roots_;
  std::vector<bool> external_roots_active_;
  uint64_t next_external_root_id_ = 1;
  uint64_t collections_ = 0;

  // GC epoch for identity-sensitive caches outside the heap (the JIT's
  // inline caches in JitRuntimeBridges): heap object ids are RECYCLED
  // after a sweep, so a cache keyed on (obj_id, shape_version, key)
  // survives an id reuse and serves the DEAD object's stale entry. Bump
  // the epoch every completed collection so caches can fold it into
  // their key and self-invalidate across GC cycles.

  uint64_t last_pause_ns_ = 0;
  uint64_t total_recovered_ = 0;

private:
  IncrementalState gc_state_ = IncrementalState::Idle;
  bool stop_the_world_ = true;
  bool collection_requested_ = false;
  bool current_collection_full_ = false;
  size_t minor_collections_since_full_ = 0;
  size_t full_collection_interval_ = 4;
  uint8_t promotion_age_threshold_ = 4;

  std::vector<Value> mark_worklist_;
  std::unordered_set<uint32_t> marked_arrays_;
  std::unordered_set<uint32_t> marked_objects_;
  std::unordered_set<uint32_t> marked_sets_;
  std::unordered_set<uint32_t> marked_closures_;
  std::unordered_set<uint32_t> marked_strings_;
  std::unordered_set<uint32_t> marked_string_cursors_;
  std::unordered_set<uint32_t> marked_iterators_;
  std::unordered_set<uint32_t> marked_bound_methods_;
  std::unordered_set<uint32_t> marked_ranges_;
  std::unordered_set<uint32_t> marked_errors_;
  std::unordered_set<uint32_t> marked_enums_;
  std::unordered_set<uint32_t> marked_coroutines_;
  std::unordered_set<uint32_t> marked_threads_;
  std::unordered_set<uint32_t> marked_intervals_;
  std::unordered_set<uint32_t> marked_timeouts_;
  std::unordered_set<uint32_t> marked_channels_;
  std::unordered_set<uint32_t> marked_waitgroups_;

  std::unordered_map<uint32_t, uint8_t> array_ages_;
  std::unordered_map<uint32_t, uint8_t> object_ages_;
  std::unordered_map<uint32_t, uint8_t> set_ages_;
  std::unordered_map<uint32_t, uint8_t> closure_ages_;
  std::unordered_map<uint32_t, uint8_t> string_ages_;
  std::unordered_set<uint32_t> old_arrays_;
  std::unordered_set<uint32_t> old_objects_;
  std::unordered_set<uint32_t> old_sets_;
  std::unordered_set<uint32_t> old_closures_;
  std::unordered_set<uint32_t> old_strings_;
  std::unordered_set<uint32_t> old_string_cursors_;

  std::vector<Value> root_stack_snapshot_;
  std::vector<Value> root_locals_snapshot_;
  const std::unordered_map<std::string, Value> *root_globals_ptr_ = nullptr;
  std::vector<uint32_t> root_closures_snapshot_;
  std::vector<Value> root_extra_roots_snapshot_;
  std::function<std::optional<Value>(uint32_t)> open_local_reader_snapshot_;

  std::vector<uint32_t> sweep_keys_;
  size_t sweep_index_ = 0;
  IncrementalState sweep_phase_ = IncrementalState::Idle;
  mutable std::recursive_mutex mutex_;

  // Owner-thread fast path for read accessors (closure/array/object/
  // string lookups in dispatch hot paths). The heap is mutated and read
  // on the VM thread; other threads must not touch it directly (they
  // defer work via Scheduler::deferToVM / EventQueue, which run on the
  // VM thread). Access from the owner thread skips the recursive mutex
  // (measured ~6.5% of a closure-call benchmark: one lock/unlock pair
  // per closure lookup); any other thread still takes the lock, so an
  // accidental off-thread access stays safe.
  std::atomic<std::thread::id> owner_thread_id_{};
  std::thread::id ownerThread() const {
    return owner_thread_id_.load(std::memory_order_relaxed);
  }
  void setOwnerThread() {
    owner_thread_id_.store(std::this_thread::get_id(),
                           std::memory_order_relaxed);
  }
  bool onOwnerThread() const {
    return ownerThread() == std::this_thread::get_id();
  }

  std::vector<std::pair<uint32_t, ObjectEntry>> finalizer_queue_;
  bool hasFinalizers() const { return !finalizer_queue_.empty(); }
  std::vector<std::pair<uint32_t, ObjectEntry>> drainFinalizerQueue();
};

} // namespace havel::compiler
