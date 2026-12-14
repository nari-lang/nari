#include "gc.h"
#include "core_types.h"
#include "runtime.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>

#ifdef __linux__
#include <malloc.h>
#endif
#ifdef _MSC_VER
#include <intrin.h>
#endif

GarbageCollector GarbageCollector::singleton;

// if the tracking map can't grow due to OOM, drop the entry rather than throw
void GarbageCollector::track(HeapHeader *p, TrackedType type) noexcept {
    if (!p || !enabled || p->gc_tracked) {
        return;
    }

    // NaN-boxed Value = 8 bytes
    constexpr size_t VALUE_SIZE_ESTIMATE = 8;
    // header sizes come from sizeof, so the estimate tracks the structs instead of differing from constants.
    size_t est = 0;
    switch (type) {
        case TrackedType::Array:
            est = sizeof(ArrayObj) + static_cast<ArrayObj *>(p)->v.capacity() * VALUE_SIZE_ESTIMATE;
            break;
        case TrackedType::Object:
            est = sizeof(ObjectObj) + static_cast<ObjectObj *>(p)->field_count() * VALUE_SIZE_ESTIMATE;
            break;
        case TrackedType::ClassInstance:
            est = sizeof(ClassInstance) + static_cast<ClassInstance *>(p)->field_values.capacity() * VALUE_SIZE_ESTIMATE;
            break;
        case TrackedType::String:
            est = sizeof(StringObj);
            break;
        case TrackedType::Bytes:
            est = sizeof(BytesObj) + static_cast<BytesObj *>(p)->v.capacity();
            break;
        case TrackedType::Function:
            est = sizeof(FunctionData);
            break;
        default:
            est = 64;
            break;
    }

    p->gc_est = (est > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(est);
    // Allocation failure aborts process-wide (new_handler installed in main),
    // so push_back here cannot throw.
    p->gc_index = tracked_objects.size();
    tracked_objects.push_back(p);
    uint8_t fl = 0;
    if (p->gc_fast_obj) {
        const uint32_t fcnt = (est > sizeof(ObjectObj)) ? static_cast<uint32_t>((est - sizeof(ObjectObj)) / sizeof(Value)) : 0u;
        fl = static_cast<uint8_t>(kGcFlagFastObj | ((fcnt & 7u) << 2));
    }
    tracked_flags.push_back(fl);
    p->gc_tracked = true;
    tracked_count = tracked_objects.size();

    allocation_count++;
    total_allocated++;
    estimated_memory_usage += est;

    if (tracked_count > peak_tracked) {
        peak_tracked = tracked_count;
    }
    if (memory_target > 0 && estimated_memory_usage > memory_target) {
        trigger_collection = true;
    }
    if (tracked_count >= collection_target) {
        trigger_collection = true;
    }
}

void GarbageCollector::untrack(HeapHeader *p) {
    if (!p || !p->gc_tracked) {
        return;
    }
    const size_t index = p->gc_index;
    HeapHeader *last = tracked_objects.back();
    if (index + 1 != tracked_objects.size()) {
        tracked_objects[index] = last;
        tracked_flags[index] = tracked_flags.back();
        last->gc_index = index;
    }
    tracked_objects.pop_back();
    tracked_flags.pop_back();
    p->gc_tracked = false;
    size_t est = p->gc_est;
    estimated_memory_usage = (estimated_memory_usage >= est) ? estimated_memory_usage - est : 0;
    tracked_count = tracked_objects.size();
}

// mark phase
void GarbageCollector::mark_ptr(HeapHeader *p) {
    if (!p) {
        return;
    }
    p->gc_marked = true;
    if (p->gc_tracked && p->gc_index < tracked_flags.size()) {
        tracked_flags[p->gc_index] |= kGcFlagMarked;
    }
}

bool GarbageCollector::is_marked(HeapHeader *p) const {
    return p && p->gc_marked;
}

void GarbageCollector::clear_marks() {
    for (size_t i = 0; i < tracked_objects.size(); i++) {
        tracked_objects[i]->gc_marked = false;
        tracked_flags[i] &= static_cast<uint8_t>(~kGcFlagMarked);
    }
}

// iterative mark: an explicit worklist keeps C-stack usage independent of data shape
void GarbageCollector::mark_value(const Value &root) {
    auto push = [this](const Value &v) {
        if (v.is_heap()) {
            HeapHeader *p = v.heap_ptr();
            if (p && !p->gc_marked) {
                p->gc_marked = true;
                if (p->gc_tracked && p->gc_index < tracked_flags.size()) {
                    tracked_flags[p->gc_index] |= kGcFlagMarked;
                }
                mark_stack.push_back(v.raw_bits());
            }
        }
    };
    push(root);
    while (!mark_stack.empty()) {
        const Value v = Value::from_raw(mark_stack.back());
        mark_stack.pop_back();
        HeapHeader *p = v.heap_ptr();
        switch (p->type_tag) {
            case ValueTag::String:
                push(static_cast<StringObj *>(p)->getter_key_cache);
                break;
            case ValueTag::Array:
                for (const auto &elem : static_cast<ArrayObj *>(p)->v) {
                    push(elem);
                }
                if (auto *properties = static_cast<ArrayObj *>(p)->properties.get()) {
                    for (const Value &field : properties->fields) {
                        push(field);
                    }
                    if (properties->extras) {
                        push(properties->extras->lazy_payload);
                        if (properties->extras->lazy_captures) {
                            for (const auto &cell : *properties->extras->lazy_captures) {
                                if (cell) {
                                    push(*cell);
                                }
                            }
                        }
                    }
                    if (properties->dict_mode) {
                        for (const Value &v : properties->dict_values()) {
                            push(v);
                        }
                    }
                }
                break;
            case ValueTag::Object: {
                auto *obj = static_cast<ObjectObj *>(p);
                // shape-mode storage.
                for (const Value &f : obj->fields) {
                    push(f);
                }
                if (obj->extras) {
                    push(obj->extras->lazy_payload);
                    if (obj->extras->lazy_captures) {
                        for (const auto &cell : *obj->extras->lazy_captures) {
                            if (cell) {
                                push(*cell);
                            }
                        }
                    }
                }
                // dict-mode storage
                if (obj->dict_mode) {
                    for (const Value &v : obj->dict_values()) {
                        push(v);
                    }
                }
                break;
            }
            case ValueTag::Handle: {
                auto *h = static_cast<HandleData *>(p);
                push(h->result);
                push(h->error);
                break;
            }
            case ValueTag::ClassInstance:
                for (const Value &f : static_cast<ClassInstance *>(p)->field_values) {
                    push(f);
                }
                break;
            case ValueTag::Function: {
                auto *fd = static_cast<FunctionData *>(p);
                if (fd->captures) {
                    for (const auto &cell : *fd->captures) {
                        if (cell) {
                            push(*cell);
                        }
                    }
                }
                if (fd->properties) {
                    for (const Value &field : fd->properties->fields) {
                        push(field);
                    }
                    if (fd->properties->extras) {
                        push(fd->properties->extras->lazy_payload);
                        if (fd->properties->extras->lazy_captures) {
                            for (const auto &cell : *fd->properties->extras->lazy_captures) {
                                if (cell) {
                                    push(*cell);
                                }
                            }
                        }
                    }
                    if (fd->properties->dict_mode) {
                        for (const Value &v : fd->properties->dict_values()) {
                            push(v);
                        }
                    }
                }
                break;
            }
            case ValueTag::Delegate: {
                auto *d = static_cast<DelegateData *>(p);
                push(d->target);
                push(d->handler);
                break;
            }
            default:
                break;
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
#define NARI_PREFETCH(addr) __builtin_prefetch(addr, 0, 1)
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM))
#define NARI_PREFETCH(addr) __prefetch(addr)
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#define NARI_PREFETCH(addr) _mm_prefetch(reinterpret_cast<const char *>(addr), _MM_HINT_T0)
#else
#define NARI_PREFETCH(addr) ((void)(addr))
#endif

// sweep phase: collect cycle garbage.
//  1. find unreachable tracked_objects, drop from registry
//  2. clear containers -> breaks cycles, may cascade-free children
//  3. delete what remains
size_t GarbageCollector::sweep() {
    if (!enabled) {
        return 0;
    }

    static const size_t kGcPrefetch = []() -> size_t {
        if (const char *e = getenv("NARI_GC_PREFETCH")) {
            long v = strtol(e, nullptr, 10);
            if (v >= 0 && v < 4096) {
                return static_cast<size_t>(v);
            }
        }
        return 16;
    }();
    // Single-pass forward sweep using the compact parallel `tracked_flags` array:
    // dead inline-only ObjectObjs are reclaimed without dereferencing their heap
    // cache lines at all, avoiding L3/DRAM misses on bulk short-lived objects.
    HeapHeader **const objs = tracked_objects.data();
    uint8_t *const fls = tracked_flags.data();
    const size_t total = tracked_objects.size();
    size_t live_count = 0;
    size_t freed_est = 0;
    ObjectObj::pool.reserve_free(total);
    void **obj_free_cur = ObjectObj::pool.free_cur_ref();
    for (size_t i = 0; i < total; i++) {
        const uint8_t fl = fls[i];
        if (NARI_LIKELY((fl & (kGcFlagMarked | kGcFlagFastObj)) == kGcFlagFastObj)) {
            freed_est += sizeof(ObjectObj) + static_cast<size_t>(fl >> 2) * sizeof(Value);
            *obj_free_cur++ = objs[i];
            continue;
        }
        HeapHeader *g = objs[i];
        if (fl & kGcFlagMarked) {
            g->gc_index = live_count;
            g->gc_marked = false;
            objs[live_count] = g;
            fls[live_count] = fl & static_cast<uint8_t>(~kGcFlagMarked);
            live_count++;
            continue;
        }
        freed_est += g->gc_est;
        if (NARI_LIKELY(g->gc_fast_obj)) {
            *obj_free_cur++ = g;
            continue;
        }
        switch (g->type_tag) {
            case ValueTag::Object: {
                auto *obj = static_cast<ObjectObj *>(g);
                if (NARI_LIKELY(obj->inline_fields_active && !obj->extras && !obj->dict)) {
                    *obj_free_cur++ = obj;
                } else {
                    ObjectObj::pool.free_cur_ref() = obj_free_cur;
                    delete obj;
                    obj_free_cur = ObjectObj::pool.free_cur_ref();
                }
                break;
            }
            case ValueTag::String: {
                auto *sobj = static_cast<StringObj *>(g);
                if (NARI_LIKELY(memory_limit == 0 && recycled_strings.size() < 32768 && sobj->s.capacity() <= 256)) {
                    sobj->getter_key_cache = Value::none();
                    if (NARI_UNLIKELY(sobj->field_id != UINT32_MAX || sobj->cached_shape != nullptr)) {
                        sobj->invalidate_field_cache();
                    }
                    sobj->immutable = false;
                    sobj->js_getter_prefix = false;
                    sobj->gc_marked = false;
                    sobj->gc_tracked = false;
                    recycled_strings.push_back(sobj);
                } else {
                    delete sobj;
                }
                break;
            }
            case ValueTag::Array: {
                auto *aobj = static_cast<ArrayObj *>(g);
                if (NARI_LIKELY(
                        memory_limit == 0 && recycled_arrays.size() < 16384 && !aobj->properties && aobj->v.capacity() > 0 &&
                        aobj->v.capacity() <= 32
                    )) {
                    aobj->v.clear();
                    aobj->gc_marked = false;
                    aobj->gc_tracked = false;
                    recycled_arrays.push_back(aobj);
                } else {
                    delete aobj;
                }
                break;
            }
            case ValueTag::Function:
                delete static_cast<FunctionData *>(g);
                break;
            case ValueTag::ClassInstance:
                delete static_cast<ClassInstance *>(g);
                break;
            case ValueTag::Handle:
                delete static_cast<HandleData *>(g);
                break;
            case ValueTag::Delegate:
                delete static_cast<DelegateData *>(g);
                break;
            case ValueTag::Bytes:
                delete static_cast<BytesObj *>(g);
                break;
            case ValueTag::Regex:
                delete static_cast<RegexObj *>(g);
                break;
            default:
                break;
        }
    }
    ObjectObj::pool.free_cur_ref() = obj_free_cur;
    const size_t garbage_count = total - live_count;
    tracked_count = live_count;
    estimated_memory_usage = (estimated_memory_usage >= freed_est) ? estimated_memory_usage - freed_est : 0;
    tracked_objects.resize(live_count);
    tracked_flags.resize(live_count);

    return garbage_count;
}

// full collection
size_t GarbageCollector::collect(const std::vector<const Value *> &roots) {
    if (!this->enabled) {
        return 0;
    }
    this->total_collections++;
    for (const Value *root : roots) {
        if (root) {
            mark_value(*root);
        }
    }
    // don't retain a pathologically grown worklist across collections (512KB cap)
    if (this->mark_stack.capacity() > 65536) {
        this->mark_stack.shrink_to_fit();
    }
    size_t collected = sweep();
    this->total_collected += collected;
    reset_allocation_count();
    this->collection_target = this->tracked_count + std::max(this->collection_threshold, this->tracked_count);
    if (memory_limit > 0) {
        memory_target = std::max(memory_limit, estimated_memory_usage * 2);
    }
    return collected;
}

size_t GarbageCollector::force_collect(const std::vector<const Value *> &roots) {
    bool old = trigger_collection;
    trigger_collection = true;
    size_t r = collect(roots);
    trigger_collection = old;
    return r;
}

// TODO?: consolidate these variables into the Stats struct so that we can just directly return that instead of copying
GarbageCollector::Stats GarbageCollector::get_stats() const {
    return Stats{ tracked_count,   allocation_count, total_collections,    total_collected,
                  total_allocated, peak_tracked,     collection_threshold, enabled };
}
