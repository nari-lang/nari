#include "core_types.h"
#ifdef NARI_AOT_NO_INTERPRETER
#include "aot/aot_runtime_hooks.h"
#endif
#include "compiler_support.h"
#include "gc.h"

#include <algorithm>
#include <new>
#include <stdlib.h>
#include <vector>

// Heap-object header free-list pools (fast path inlined in core_types.h).
void HeaderPool::grow_free_stack(std::size_t extra) noexcept {
    const std::size_t used = static_cast<std::size_t>(free_cur - free_beg);
    const std::size_t cap = static_cast<std::size_t>(free_cap - free_beg);
    std::size_t new_cap = cap ? cap * 2 : 1024;
    if (new_cap < used + extra) {
        new_cap = used + extra;
    }
    void **nb = static_cast<void **>(std::realloc(free_beg, new_cap * sizeof(void *)));
    if (!nb) {
        std::abort();
    }
    free_beg = nb;
    free_cur = nb + used;
    free_cap = nb + new_cap;
}

void *HeaderPool::allocate_slow(std::size_t size) {
    const std::size_t stride = (size + 15) & ~std::size_t(15);
    if (NARI_UNLIKELY(static_cast<std::size_t>(bump_end - bump) < stride)) {
        constexpr std::size_t kChunkBytes = 256 * 1024;
        char *chunk = static_cast<char *>(::operator new(kChunkBytes));
        *reinterpret_cast<void **>(chunk) = chunk_list;
        chunk_list = chunk;
        bump = chunk + 16;
        bump_end = chunk + kChunkBytes;
    }
    void *ptr = bump;
    bump += stride;
    return ptr;
}

template struct PooledHeapObject<StringObj>;
template struct PooledHeapObject<ArrayObj>;
template struct PooledHeapObject<ObjectObj>;
template struct PooledHeapObject<ObjectExtras>;
template struct PooledHeapObject<FunctionData>;

Value Value::make_array() {
    Value val;
    auto &gc = GarbageCollector::instance();
    ArrayObj *arr = gc.pop_recycled_array();
    if (NARI_UNLIKELY(!arr)) {
        arr = new ArrayObj();
        arr->type_tag = ValueTag::Array;
    }
    gc.track(arr, GarbageCollector::TrackedType::Array);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr);
    return val;
}

Value Value::make_array(std::vector<Value> elements) {
    Value val;
    auto *arr = new ArrayObj();
    arr->type_tag = ValueTag::Array;
    arr->v = std::move(elements);
    GarbageCollector::instance().track(arr, GarbageCollector::TrackedType::Array);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr);
    return val;
}

Value Value::make_array(const Value *elements, size_t count) {
    Value val;
    auto &gc = GarbageCollector::instance();
    ArrayObj *arr = gc.pop_recycled_array();
    if (NARI_UNLIKELY(!arr)) {
        arr = new ArrayObj();
        arr->type_tag = ValueTag::Array;
    }
    if (count > 0) {
        if (arr->v.capacity() < count) {
            arr->v.reserve(count);
        }
        std::memcpy(arr->v.storage_begin, elements, count * sizeof(Value));
        arr->v.storage_end = arr->v.storage_begin + count;
    }
    gc.track(arr, GarbageCollector::TrackedType::Array);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr);
    return val;
}

Value Value::make_bytes() {
    Value val;
    auto *bytes = new BytesObj();
    GarbageCollector::instance().track(bytes, GarbageCollector::TrackedType::Bytes);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(bytes);
    return val;
}

Value Value::make_bytes(std::vector<uint8_t> elements) {
    Value val;
    auto *bytes = new BytesObj();
    bytes->v = ByteArray(std::move(elements));
    GarbageCollector::instance().track(bytes, GarbageCollector::TrackedType::Bytes);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(bytes);
    return val;
}

Value Value::make_bytes(const uint8_t *elements, size_t count) {
    std::vector<uint8_t> copy;
    if (elements && count > 0) {
        copy.assign(elements, elements + count);
    }
    return make_bytes(std::move(copy));
}

Value Value::make_object() {
    Value val;
    auto *obj = new ObjectObj();
    obj->type_tag = ValueTag::Object;
    GarbageCollector::instance().track(obj, GarbageCollector::TrackedType::Object);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(obj);
    return val;
}

Value Value::make_object(ObjectObj *entries) {
    Value val;
    if (entries) {
        // entries is already tracked by the collector; just wrap it.
        val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(entries);
    } else {
        auto *obj = new ObjectObj();
        obj->type_tag = ValueTag::Object;
        GarbageCollector::instance().track(obj, GarbageCollector::TrackedType::Object);
        val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(obj);
    }
    return val;
}

HandlePtr Value::make_handle_ptr() {
    auto *handle = new HandleData();
    handle->type_tag = ValueTag::Handle;
    GarbageCollector::instance().track(handle, GarbageCollector::TrackedType::Handle);
    return handle;
}

Value Value::make_handle(HandlePtr handlePtr) {
    Value val;
    if (handlePtr) {
        val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(handlePtr);
    }
    return val;
}

struct ObjectDict {
    static constexpr uint32_t kEmpty = UINT32_MAX;
    struct Bucket {
        uint32_t fid = kEmpty;
        uint32_t slot = 0;
    };
    NariVec<Bucket> buckets;
    uint32_t mask = 0;
    mutable uint32_t last_fid = kEmpty;
    mutable uint32_t last_slot = kEmpty;
    NariVec<Value> values;
    NariVec<uint32_t> key_fids;

    void init_capacity(size_t expected) {
        size_t cap = 16;
        while (cap * 2 < expected * 3) {
            cap <<= 1;
        }
        buckets.assign(cap, Bucket{});
        mask = static_cast<uint32_t>(cap - 1);
        values.reserve(expected);
        key_fids.reserve(expected);
    }

    void rehash(size_t new_cap) {
        NariVec<Bucket> nb;
        nb.assign(new_cap, Bucket{});
        const uint32_t nmask = static_cast<uint32_t>(new_cap - 1);
        for (const Bucket &b : buckets) {
            if (b.fid == kEmpty) {
                continue;
            }
            uint32_t idx = (b.fid * 2654435761u) & nmask;
            while (nb[idx].fid != kEmpty) {
                idx = (idx + 1) & nmask;
            }
            nb[idx] = b;
        }
        buckets = std::move(nb);
        mask = nmask;
    }

    NARI_ALWAYS_INLINE uint32_t find_slot(uint32_t fid) const noexcept {
        if (NARI_LIKELY(fid == last_fid && last_slot != kEmpty)) {
            return last_slot;
        }
        if (NARI_UNLIKELY(buckets.empty())) {
            return kEmpty;
        }
        const Bucket *b = buckets.data();
        const uint32_t m = mask;
        uint32_t idx = (fid * 2654435761u) & m;
        for (;;) {
            const uint32_t bf = b[idx].fid;
            if (bf == fid) {
                last_fid = fid;
                last_slot = b[idx].slot;
                return b[idx].slot;
            }
            if (bf == kEmpty) {
                return kEmpty;
            }
            idx = (idx + 1) & m;
        }
    }

    bool set_by_id(uint32_t fid, Value val) {
        if (NARI_LIKELY(fid == last_fid && last_slot != kEmpty)) {
            values[last_slot] = std::move(val);
            return false;
        }
        if (NARI_UNLIKELY(buckets.empty())) {
            init_capacity(16);
        } else if (NARI_UNLIKELY((values.size() + 1) * 10 >= buckets.size() * 7)) {
            rehash(buckets.size() * 2);
        }
        Bucket *b = buckets.data();
        const uint32_t m = mask;
        uint32_t idx = (fid * 2654435761u) & m;
        for (;;) {
            const uint32_t bf = b[idx].fid;
            if (bf == fid) {
                last_fid = fid;
                last_slot = b[idx].slot;
                values[b[idx].slot] = std::move(val);
                return false;
            }
            if (bf == kEmpty) {
                const uint32_t slot = static_cast<uint32_t>(values.size());
                b[idx] = Bucket{fid, slot};
                values.push_back(std::move(val));
                key_fids.push_back(fid);
                last_fid = fid;
                last_slot = slot;
                return true;
            }
            idx = (idx + 1) & m;
        }
    }

    void clear() noexcept {
        for (Bucket &b : buckets) {
            b.fid = kEmpty;
        }
        last_fid = kEmpty;
        last_slot = kEmpty;
        values.clear();
        key_fids.clear();
    }
};

void delete_object_dict(ObjectDict *p) noexcept {
    delete p;
}

ObjectObj::ObjectObj() : shape(object_shape_registry().empty_shape()) {
}

std::vector<std::string> ObjectObj::get_keys() const {
    std::vector<std::string> out;
    if (dict_mode && dict) {
        out.reserve(dict->key_fids.size());
        for (uint32_t fid : dict->key_fids) {
            out.push_back(field_name(fid));
        }
    } else {
        out.reserve(shape->field_ids.size());
        for (size_t i = 0; i < shape->field_ids.size(); i++) {
            out.push_back(shape->name_at(i));
        }
    }
    return out;
}

size_t ObjectObj::iter_field_count() const noexcept {
    if (dict_mode && dict) {
        return dict->key_fids.size();
    }
    return shape ? shape->field_ids.size() : 0;
}

uint32_t ObjectObj::iter_field_id(size_t i) const noexcept {
    if (dict_mode && dict) {
        return dict->key_fids[i];
    }
    return shape->field_ids[i];
}

const std::string &ObjectObj::iter_field_name(size_t i) const noexcept {
    return field_name(iter_field_id(i));
}

const Value *ObjectObj::iter_field_value(size_t i) const {
    if (dict_mode && dict) {
        return &dict->values[i];
    }
    return materialize_lazy_field(static_cast<uint32_t>(i));
}

Value *ObjectObj::get_field(const std::string &name) noexcept {
    return get_field_by_id(intern_field(name));
}

const Value *ObjectObj::get_field(const std::string &name) const noexcept {
    return get_field_by_id(intern_field(name));
}

const Value *ObjectObj::get_field_by_id(uint32_t fid) const noexcept {
    if (dict_mode && dict) {
        const uint32_t slot = dict->find_slot(fid);
        return slot != ObjectDict::kEmpty ? &dict->values[slot] : nullptr;
    }
    const uint32_t slot = shape->slot_of(fid);
    return slot != ObjectShape::NoSlot ? materialize_lazy_field(slot) : nullptr;
}

Value *ObjectObj::materialize_lazy_field(uint32_t slot) const {
    if (slot >= fields.size()) {
        return nullptr;
    }
    const uint64_t bit = slot < 64 ? uint64_t{1} << slot : 0;
    if (bit && (lazy_field_mask & bit) && extras && extras->lazy_field_factory) {
        fields[slot] = extras->lazy_field_factory(extras->lazy_field_context, this, slot);
        lazy_field_mask &= ~bit;
        if (lazy_field_mask == 0 && extras->variant_desc == 0) {
            // variant objects keep their payload in lazy_payload; never reset it
            extras->lazy_field_context = nullptr;
            extras->lazy_field_factory = nullptr;
            extras->lazy_field_invoker = nullptr;
            extras->lazy_payload = Value::none();
            extras->lazy_captures.reset();
        }
    }
    return &fields[slot];
}

void ObjectObj::clear_lazy_field(uint32_t slot) noexcept {
    if (slot < 64) {
        lazy_field_mask &= ~(uint64_t{1} << slot);
    }
    if (lazy_field_mask == 0 && extras && extras->variant_desc == 0) {
        // variant objects keep their payload in lazy_payload; never reset it
        extras->lazy_field_context = nullptr;
        extras->lazy_field_factory = nullptr;
        extras->lazy_field_invoker = nullptr;
        extras->lazy_payload = Value::none();
        extras->lazy_captures.reset();
    }
}

bool ObjectObj::invoke_lazy_field(uint32_t slot, const Value *args, size_t argc, Value &result) {
    const uint64_t bit = slot < 64 ? uint64_t{1} << slot : 0;
    return bit && (lazy_field_mask & bit) && extras && extras->lazy_field_invoker &&
           extras->lazy_field_invoker(extras->lazy_field_context, this, slot, args, argc, result);
}

#if COMPILER_IS_REAL_MSVC
inline int ctzll(uint64_t x) {
    unsigned long index;
    _BitScanForward64(&index, x);
    return static_cast<int>(index);
}
#else
inline int ctzll(uint64_t x) {
    return __builtin_ctzll(x);
}
#endif

void ObjectObj::promote_to_dict_mode() {
    if (dict_mode) {
        return;
    }
    // Dict storage has no slot-level lazy hook, so realize pending fields first.
    while (lazy_field_mask) {
        const uint32_t slot = static_cast<uint32_t>(ctzll(lazy_field_mask));
        materialize_lazy_field(slot);
        clear_lazy_field(slot);
    }
    // move existing shape-mode fields into the flat field-id hash table, preserving values.
    if (dict) {
        delete_object_dict(dict);
    }
    GarbageCollector::instance().clear_fast_obj_flag(this);
    dict = new ObjectDict();
    const size_t nfields = shape->field_ids.size();
    dict->init_capacity(nfields + 16);
    for (size_t i = 0; i < nfields && i < fields.size(); i++) {
        dict->set_by_id(shape->field_ids[i], std::move(fields[i]));
    }
    if (inline_fields_active) {
        fields.reset_empty_without_free();
        inline_fields_active = false;
    } else {
        fields.clear();
        fields.shrink_to_fit();
    }
    // reset to the empty shape so any code that still reads `shape` sees a sane layout
    shape = object_shape_registry().empty_shape();
    dict_mode = true;
    shape_version++;
}

void ObjectObj::set_field(const std::string &name, Value val) {
    if (frozen) {
        return;
    }
    set_field_by_id(intern_field(name), std::move(val));
}

bool ObjectObj::has_field(const std::string &name) const noexcept {
    return has_field_by_id(intern_field(name));
}

Value *ObjectObj::get_field_by_id(uint32_t fid) noexcept {
    if (dict_mode && dict) {
        const uint32_t slot = dict->find_slot(fid);
        return slot != ObjectDict::kEmpty ? &dict->values[slot] : nullptr;
    }
    const uint32_t slot = shape->slot_of(fid);
    return slot != ObjectShape::NoSlot ? materialize_lazy_field(slot) : nullptr;
}

void ObjectObj::set_field_by_id(uint32_t fid, Value val) {
    // Same trust boundary as the string-keyed path: a frozen object rejects every write,
    // including the by-id fast path the JIT's inline caches use.
    if (frozen) {
        return;
    }
    if (dict_mode) {
        if (!dict) {
            GarbageCollector::instance().clear_fast_obj_flag(this);
            dict = new ObjectDict();
        }
        if (dict->set_by_id(fid, std::move(val))) {
            shape_version++;
        }
        return;
    }
    if (const uint32_t slot = shape->slot_of(fid); slot != ObjectShape::NoSlot) {
        clear_lazy_field(slot);
        fields[slot] = std::move(val);
        return;
    }
    if (shape->field_ids.size() >= kDictModeThreshold) {
        promote_to_dict_mode();
        dict->set_by_id(fid, std::move(val));
        shape_version++;
        return;
    }
    shape = object_shape_registry().extend(shape, fid);
    if (inline_fields_active) {
        if (fields.size() >= kInlineFieldCap) {
            detach_inline_fields_for_grow(kInlineFieldCap * 2);
        }
    } else if (fields.capacity() == 0) {
        Value *base = inline_fields_ptr();
        fields.storage_begin = base;
        fields.storage_end = base;
        fields.storage_capacity = base + kInlineFieldCap;
        inline_fields_active = true;
    }
    fields.push_back(std::move(val));
    shape_version++;
}

bool ObjectObj::has_field_by_id(uint32_t fid) const noexcept {
    if (dict_mode && dict) {
        return dict->find_slot(fid) != ObjectDict::kEmpty;
    }
    return shape->slot_of(fid) != ObjectShape::NoSlot;
}

bool ObjectObj::dict_has_cached(StringObj *sk) const noexcept {
    if (NARI_UNLIKELY(!dict)) {
        return false;
    }
    const auto *tag_ptr = reinterpret_cast<const ObjectShape *>(reinterpret_cast<uintptr_t>(dict) | uintptr_t{1});
    if (NARI_LIKELY(sk->cached_shape == tag_ptr && sk->cached_slot < dict->key_fids.size() && dict->key_fids[sk->cached_slot] == sk->field_id)) {
        return true;
    }
    const uint32_t slot = dict->find_slot(sk->field_id);
    if (slot != ObjectDict::kEmpty) {
        sk->cached_shape = tag_ptr;
        sk->cached_slot = slot;
        return true;
    }
    return false;
}

const Value *ObjectObj::dict_get_cached(StringObj *sk) const noexcept {
    if (NARI_UNLIKELY(!dict)) {
        return nullptr;
    }
    const auto *tag_ptr = reinterpret_cast<const ObjectShape *>(reinterpret_cast<uintptr_t>(dict) | uintptr_t{1});
    if (NARI_LIKELY(sk->cached_shape == tag_ptr && sk->cached_slot < dict->key_fids.size() && dict->key_fids[sk->cached_slot] == sk->field_id)) {
        return &dict->values[sk->cached_slot];
    }
    const uint32_t slot = dict->find_slot(sk->field_id);
    if (slot != ObjectDict::kEmpty) {
        sk->cached_shape = tag_ptr;
        sk->cached_slot = slot;
        return &dict->values[slot];
    }
    return nullptr;
}

void ObjectObj::dict_set_cached(StringObj *sk, Value val) {
    if (NARI_LIKELY(dict != nullptr)) {
        const auto *tag_ptr = reinterpret_cast<const ObjectShape *>(reinterpret_cast<uintptr_t>(dict) | uintptr_t{1});
        if (NARI_LIKELY(sk->cached_shape == tag_ptr && sk->cached_slot < dict->key_fids.size() && dict->key_fids[sk->cached_slot] == sk->field_id)) {
            dict->values[sk->cached_slot] = std::move(val);
            return;
        }
        dict->set_by_id(sk->field_id, std::move(val));
        if (dict->last_fid == sk->field_id && dict->last_slot != ObjectDict::kEmpty) {
            sk->cached_shape = tag_ptr;
            sk->cached_slot = dict->last_slot;
        }
        return;
    }
    set_field_by_id(sk->field_id, std::move(val));
}

static const NariVec<Value> g_empty_dict_values;

const NariVec<Value> &ObjectObj::dict_values() const noexcept {
    return (dict_mode && dict) ? dict->values : g_empty_dict_values;
}

bool ObjectObj::is_empty() const noexcept {
    if (dict_mode) {
        return !dict || dict->values.empty();
    }
    return fields.empty();
}

size_t ObjectObj::field_count() const noexcept {
    if (dict_mode) {
        return dict ? dict->values.size() : 0;
    }
    return fields.size();
}

// ClassInstance
ClassInstance::ClassInstance(std::string cn) : class_name(std::move(cn)) {
    type_tag = ValueTag::ClassInstance;
}

Value *ClassInstance::get_field(const std::string &name) noexcept {
    if (!layout) {
        return nullptr;
    }
    auto fit = layout->index.find(name);
    if (fit == layout->index.end()) {
        return nullptr;
    }
    uint32_t idx = fit->second;
    if (idx >= static_cast<uint32_t>(field_values.size())) {
        return nullptr;
    }
    return &field_values[idx];
}

const Value *ClassInstance::get_field(const std::string &name) const noexcept {
    if (!layout) {
        return nullptr;
    }
    auto fit = layout->index.find(name);
    if (fit == layout->index.end()) {
        return nullptr;
    }
    uint32_t idx = fit->second;
    if (idx >= static_cast<uint32_t>(field_values.size())) {
        return nullptr;
    }
    return &field_values[idx];
}

// ArrayObj
ArrayObj::ArrayObj() {
    type_tag = ValueTag::Array;
}

ArrayObj::~ArrayObj() = default;

const Value *ArrayObj::get_property(const std::string &name) const noexcept {
    return properties ? properties->get_field(name) : nullptr;
}

bool ArrayObj::has_property(const std::string &name) const noexcept {
    return properties && properties->has_field(name);
}

void ArrayObj::set_property(const std::string &name, Value value) {
    if (!properties) {
        properties = std::make_unique<ObjectObj>();
    }
    properties->set_field(name, std::move(value));
}

// FunctionData property bag
static uint32_t length_field_id() noexcept {
    static const uint32_t id = intern_field("length");
    return id;
}

ObjectObj *FunctionData::ensure_properties() {
    if (!properties) {
        properties = std::make_unique<ObjectObj>();
    }
    return properties.get();
}

const Value *FunctionData::get_property(const std::string &name) const noexcept {
    if (!int_length.is_none() && is_length_name(name)) {
        return &int_length;
    }
    return properties ? properties->get_field(name) : nullptr;
}

void FunctionData::set_property(const std::string &name, Value val) {
    if (is_length_name(name)) {
        if (val.is_int()) {
            int_length = val;
            return;
        }
        int_length = Value::none();
    }
    ensure_properties()->set_field(name, std::move(val));
}

const Value *FunctionData::get_property_by_id(uint32_t fid) const noexcept {
    if (fid == length_field_id() && !int_length.is_none()) {
        return &int_length;
    }
    return properties ? properties->get_field_by_id(fid) : nullptr;
}

void FunctionData::set_property_by_id(uint32_t fid, Value val) {
    if (fid == length_field_id()) {
        if (val.is_int()) {
            int_length = val;
            return;
        }
        int_length = Value::none();
    }
    ensure_properties()->set_field_by_id(fid, std::move(val));
}

std::vector<std::string> FunctionData::property_keys() const {
    std::vector<std::string> keys = properties ? properties->get_keys() : std::vector<std::string>{};
    if (!int_length.is_none()) {
        if (std::find(keys.begin(), keys.end(), "length") == keys.end()) {
            keys.emplace_back("length");
        }
    }
    return keys;
}

#ifdef NARI_AOT_NO_INTERPRETER
NariStringBuilder::~NariStringBuilder() {
    if (data_ != small_) {
        std::free(data_);
    }
}

void NariStringBuilder::grow(size_t need) {
    size_t next_cap = cap_ * 2;
    if (next_cap < need) {
        next_cap = need;
    }
    char *next = static_cast<char *>(data_ == small_ ? std::malloc(next_cap) : std::realloc(data_, next_cap));
    if (!next) {
        nari_oom_abort("string buffer allocation failed");
    }
    if (data_ == small_) {
        std::memcpy(next, small_, size_);
    }
    data_ = next;
    cap_ = next_cap;
}

void NariStringBuilder::append(const char *p, size_t n) {
    if (size_ + n > cap_) {
        grow(size_ + n);
    }
    if (n) {
        std::memcpy(data_ + size_, p, n);
    }
    size_ += n;
}

void NariStringBuilder::append(const std::string &s) {
    append(s.data(), s.size());
}

void NariStringBuilder::push(char c) {
    if (size_ == cap_) {
        grow(size_ + 1);
    }
    data_[size_++] = c;
}

std::string NariStringBuilder::str() const {
    return std::string(data_, size_);
}

namespace {

void append_value_text(const Value &v, bool in_container_context, NariVec<const void *> &seen, NariStringBuilder &out) {
    constexpr size_t kMaxDepth = 128;
    if (v.is_none()) {
        out.append("<null>", 6);
        return;
    }
    if (v.is_int()) {
        char buf[24];
        char *p = nari_small_num::format_i64(buf, v.get_int());
        out.append(buf, static_cast<size_t>(p - buf));
        return;
    }
    if (v.is_float()) {
        char buf[64];
        auto result = std::to_chars(buf, buf + sizeof(buf), v.get_float());
        out.append(buf, static_cast<size_t>(result.ptr - buf));
        return;
    }
    if (v.is_bool()) {
        if (v.get_bool()) {
            out.append("true", 4);
        } else {
            out.append("false", 5);
        }
        return;
    }
    if (v.is_string()) {
        const std::string &s = v.get_string();
        if (!in_container_context) {
            out.append(s);
            return;
        }
        out.push('"');
        out.append(s);
        out.push('"');
        return;
    }
    if (v.is_array()) {
        const void *container_ptr = v.heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                out.append("[Circular]", 10);
                return;
            }
        }
        if (seen.size() >= kMaxDepth) {
            out.append("...", 3);
            return;
        }
        seen.push_back(container_ptr);
        out.push('[');
        const auto &a = v.get_array();
        for (size_t i = 0; i < a.size(); i++) {
            if (i) {
                out.append(", ", 2);
            }
            append_value_text(a[i], true, seen, out);
        }
        out.push(']');
        seen.pop_back();
        return;
    }
    if (v.is_bytes()) {
        out.append("bytes([", 7);
        const auto &b = v.get_bytes();
        for (size_t i = 0; i < b.size(); i++) {
            if (i) {
                out.append(", ", 2);
            }
            unsigned value = b[i];
            if (value >= 100) {
                out.push(static_cast<char>('0' + value / 100));
                value %= 100;
                out.push(static_cast<char>('0' + value / 10));
                out.push(static_cast<char>('0' + value % 10));
            } else if (value >= 10) {
                out.push(static_cast<char>('0' + value / 10));
                out.push(static_cast<char>('0' + value % 10));
            } else {
                out.push(static_cast<char>('0' + value));
            }
        }
        out.append("])", 2);
        return;
    }
    if (v.is_object()) {
        const void *container_ptr = v.heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                out.append("[Circular]", 10);
                return;
            }
        }
        if (const ObjectObj *vo = v.get_obj_ptr()) {
            if (vo->extras && vo->extras->variant_desc != 0) {
                if (vo->extras->variant_kind == 0) {
                    out.append(vo->extras->variant_display);
                    return;
                }
                if (seen.size() >= kMaxDepth) {
                    out.append(vo->extras->variant_display);
                    out.append("(...)", 5);
                    return;
                }
                seen.push_back(container_ptr);
                out.append(vo->extras->variant_display);
                out.push('(');
                append_value_text(vo->extras->lazy_payload, true, seen, out);
                out.push(')');
                seen.pop_back();
                return;
            }
        }
        if (seen.size() >= kMaxDepth) {
            out.append("...", 3);
            return;
        }
        seen.push_back(container_ptr);
        out.push('{');
        const ObjectObj *o = v.get_obj_ptr();
        bool first = true;
        if (o) {
            const size_t nfields = o->iter_field_count();
            for (size_t i = 0; i < nfields; i++) {
                if (!first) {
                    out.append(", ", 2);
                }
                first = false;
                const std::string &key = o->iter_field_name(i);
                out.append(key);
                out.append(": ", 2);
                const Value *field = o->iter_field_value(i);
                if (field) {
                    append_value_text(*field, true, seen, out);
                } else {
                    out.append("<null>", 6);
                }
            }
        }
        out.push('}');
        seen.pop_back();
        return;
    }
    if (v.is_function()) {
        out.append("<function ", 10);
        const std::string &name = v.get_function().name;
        out.append(name);
        out.push('>');
        return;
    }
    if (v.is_handle()) {
        out.append("<handle>", 8);
        return;
    }
    if (v.is_class_instance()) {
        auto *ci = v.get_class_instance();
        if (!ci) {
            out.append("<instance>", 10);
            return;
        }
        const void *container_ptr = v.heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                out.append("[Circular]", 10);
                return;
            }
        }
        if (seen.size() >= kMaxDepth) {
            out.append("...", 3);
            return;
        }
        seen.push_back(container_ptr);
        out.push('<');
        out.append(ci->class_name);
        out.append(" instance", 9);
        bool first = true;
        if (ci->layout) {
            for (size_t i = 0; i < ci->layout->names.size() && i < ci->field_values.size(); i++) {
                out.append(first ? " {" : ", ", 2);
                first = false;
                out.append(ci->layout->names[i]);
                out.append(": ", 2);
                append_value_text(ci->field_values[i], true, seen, out);
            }
        }
        if (first) {
            out.push('>');
        } else {
            out.push('}');
            out.push('>');
        }
        seen.pop_back();
        return;
    }
    if (v.is_regex()) {
        const auto *regex = v.get_regex();
        if (!regex) {
            out.append("/(?:)/", 6);
            return;
        }
        out.push('/');
        out.append(regex->pattern);
        out.push('/');
        out.append(regex->flags);
        return;
    }
    if (v.is_delegate()) {
        const void *container_ptr = v.heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                out.append("[Circular]", 10);
                return;
            }
        }
        if (seen.size() >= kMaxDepth) {
            out.append("...", 3);
            return;
        }
        auto *d = v.get_delegate();
        if (!d) {
            out.append("<delegate>", 10);
            return;
        }
        seen.push_back(container_ptr);
        out.append("<delegate ", 10);
        append_value_text(d->target, true, seen, out);
        out.push('>');
        seen.pop_back();
        return;
    }
    out.append("<unknown>", 9);
}

} // namespace

const AotRuntimeHooks *g_aot_runtime_hooks = nullptr;

void nari_aot_set_runtime_hooks(const AotRuntimeHooks *hooks) {
    g_aot_runtime_hooks = hooks;
}

extern "C" __attribute__((noinline)) void nari_aot_format_value_impl(const Value *v, bool in_container_context, std::string *out) {
    NariVec<const void *> seen;
    NariStringBuilder builder;
    append_value_text(*v, in_container_context, seen, builder);
    *out = builder.str();
}

std::string nari_aot_value_to_string(const Value &v, bool in_container_context) {
    if (v.is_string()) {
        const std::string &s = v.get_string();
        if (!in_container_context) {
            return s;
        }
        std::string out;
        out.push_back('"');
        out += s;
        out.push_back('"');
        return out;
    }
    if (v.is_none()) {
        return "<null>";
    }
    if (v.is_bool()) {
        return v.get_bool() ? "true" : "false";
    }
    std::string fallback;
    if (g_aot_runtime_hooks && g_aot_runtime_hooks->format_value) {
        g_aot_runtime_hooks->format_value(v, in_container_context, fallback);
    }
    return fallback;
}
#endif
