#pragma once

#include "aot_vector.h"
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "compiler_support.h"
struct Value;
struct HandleData;
struct HeapHeader;
struct StringObj;
struct ArrayObj;

// Precise mark-and-sweep GC. It is the sole reclaimer of heap objects: every
// tracked object is freed by the sweep once it becomes unreachable from the
// roots. Run at allocator-paced safe-points during execution.
class GarbageCollector {
  public:
    static GarbageCollector &instance() {
        return singleton;
    }

    enum class TrackedType {
        Array,
        Object,
        Handle,
        ClassInstance,
        Function,
        String,
        Bytes,
        Unknown
    };

    // Track a heap object so the mark-sweep collector can reclaim it.
    // noexcept since on OOM the entry is silently dropped
    void track(HeapHeader *p, TrackedType type) noexcept;

    static constexpr uint8_t kGcFlagMarked = 0x01;
    static constexpr uint8_t kGcFlagFastObj = 0x02;

    // Inline fast-path tracking when the caller already knows the object's byte estimate.
    // Defined in core_types_inline.h once HeapHeader is complete.
    inline void track_sized(HeapHeader *p, uint32_t est) noexcept;
    NARI_ATTR_ALWAYS_INLINE inline void track_new_fast(HeapHeader *p, uint32_t est) noexcept;
    inline void clear_fast_obj_flag(HeapHeader *p) noexcept;

    // mark phase
    void mark_value(const Value &v);

    // collection
    size_t sweep();
    size_t collect(const NariVec<const Value *> &roots);
    size_t force_collect(const NariVec<const Value *> &roots);
    void grow_tracked_for_aot() {
        grow_tracked();
    }

    // statistics
    size_t get_tracked_count() const {
        return tracked_count;
    }

    bool should_collect() const {
        return trigger_collection;
    }
    const bool *trigger_collection_ptr() const noexcept {
        return &trigger_collection;
    }
    void reset_allocation_count() {
        allocation_count = 0;
        trigger_collection = false;
    }

    void set_collection_threshold(size_t t) {
        collection_threshold = t;
        collection_target = tracked_count + t;
    }

    void set_enabled(bool e) {
        enabled = e;
    }
    bool is_enabled() const {
        return enabled;
    }

    void set_memory_limit(size_t limit) {
        memory_limit = limit;
        memory_target = limit;
    }
    size_t get_estimated_memory_usage() const {
        return estimated_memory_usage;
    }

    struct Stats {
        size_t tracked_count;
        size_t allocation_count;
        size_t total_collections;
        size_t total_collected;
        size_t total_allocated;
        size_t peak_tracked;
        size_t collection_threshold;
        bool enabled;
    };
    Stats get_stats() const;

    StringObj *pop_recycled_string() noexcept {
        if (!recycled_strings.empty()) {
            StringObj *s = recycled_strings.back();
            recycled_strings.pop_back();
            return s;
        }
        if (!recycled_strings_heap.empty()) {
            StringObj *s = recycled_strings_heap.back();
            recycled_strings_heap.pop_back();
            return s;
        }
        return nullptr;
    }
    inline StringObj *pop_recycled_string_for(size_t len) noexcept;
    ArrayObj *pop_recycled_array() noexcept {
        if (recycled_arrays.empty()) {
            return nullptr;
        }
        ArrayObj *a = recycled_arrays.back();
        recycled_arrays.pop_back();
        return a;
    }

  private:
    static GarbageCollector singleton;
    GarbageCollector() = default;
    ~GarbageCollector() {
        std::free(tracked_objs);
        std::free(tracked_fls);
    }
    GarbageCollector(const GarbageCollector &) = delete;
    GarbageCollector &operator=(const GarbageCollector &) = delete;

    // compact registry of tracked heap objects
    // tracked_fls mirrors tracked_objs with mark, fast_obj and inline field flags
    NARI_ATTR_NOINLINE NARI_ATTR_COLD void grow_tracked();
    HeapHeader **tracked_objs = nullptr;
    uint8_t *tracked_fls = nullptr;
    size_t tracked_count = 0;
    size_t tracked_cap = 0;
    NariVec<StringObj *> recycled_strings;
    NariVec<StringObj *> recycled_strings_heap;
    NariVec<ArrayObj *> recycled_arrays;

    size_t allocation_count = 0;
    size_t collection_threshold = 32768;
    size_t collection_target = 32768;
    bool trigger_collection = false;
    bool enabled = true;

    size_t total_collections = 0;
    size_t total_collected = 0;
    size_t total_allocated = 0;
    size_t peak_tracked = 0;

    size_t memory_limit = 0;
    // trigger point for the memory-based collection heuristic
    size_t memory_target = 0;
    size_t estimated_memory_usage = 0;

    // mark-phase worklist
    NariVec<uint64_t> mark_stack;
};
