#pragma once
// Inline method definitions for core_types.h
#include "core_types.h"

inline ObjectShapeRegistry::ObjectShapeRegistry() {
    auto empty = std::make_unique<ObjectShape>();
    this->empty = empty.get();
    shapes.push_back(std::move(empty));
}

inline const ObjectShape *ObjectShapeRegistry::empty_shape() const {
    return this->empty;
}

inline const ObjectShape *ObjectShapeRegistry::extend(const ObjectShape *base, uint32_t fid) {
    if (!base) {
        base = this->empty;
    }
    if (base->slot_of(fid) != ObjectShape::NoSlot) {
        return base;
    }

    auto it = base->transitions.find(fid);
    if (it != base->transitions.end()) {
        return it->second;
    }

    auto next = std::make_unique<ObjectShape>();
    next->field_ids = base->field_ids;
    next->field_mask = base->field_mask | (uint64_t{1} << (fid & 63));
    next->field_ids.push_back(fid);
    const ObjectShape *ptr = next.get();
    this->shapes.push_back(std::move(next));
    base->transitions.emplace(fid, ptr);
    return ptr;
}

#ifndef NARI_AOT_NO_INTERPRETER
inline std::unordered_map<std::string, uint32_t> &field_intern_map() {
    static std::unordered_map<std::string, uint32_t> map;
    return map;
}
#endif

inline NariVec<std::string> &field_intern_names() {
    static NariVec<std::string> names;
    return names;
}

inline uint32_t intern_field_slow(const std::string &name) {
    auto &names = field_intern_names();
#ifdef NARI_AOT_NO_INTERPRETER
    for (uint32_t i = 0; i < names.size(); ++i) {
        if (names[i] == name) {
            return i;
        }
    }
#else
    auto &map = field_intern_map();
    auto it = map.find(name);
    if (it != map.end()) {
        return it->second;
    }
#endif
    uint32_t id = names.size();
    names.push_back(name);
#ifndef NARI_AOT_NO_INTERPRETER
    map.emplace(names.back(), id);
#endif
    return id;
}

inline uint32_t intern_field(const std::string &name) {
    // short names hit a direct-mapped cache keyed by the packed name bytes
    // this skips the string hash and bucket walk of field_intern_map.
    const size_t len = name.size();
    if (len == 0) {
        return intern_field_slow(name);
    }
    if (len - 1 < 8) { // 1..8 bytes (len 0 stays on the slow path)
        struct ShortNameEntry {
            uint64_t key;
            uint32_t len;
            uint32_t fid;
        };
        static ShortNameEntry short_cache[4096] = {};
        uint64_t key = 0;
        std::memcpy(&key, name.data(), len);
        ShortNameEntry &e = short_cache[(key * 0x9E3779B97F4A7C15ull >> 52) & 4095];
        if (e.key == key && e.len == len) {
            return e.fid;
        }
        uint32_t id = intern_field_slow(name);
        e.key = key;
        e.len = len;
        e.fid = id;
        return id;
    }

    // Repeated long property names are common in transpiled JavaScript.
    // Avoid hashing the whole string on a hit.
    struct LongNameEntry {
        uint64_t key = 0;
        uint32_t len = 0;
        uint32_t fid = 0;
    };
    static LongNameEntry long_cache[4096] = {};
    uint64_t first;
    uint64_t last;
    std::memcpy(&first, name.data(), sizeof(first));
    std::memcpy(&last, name.data() + len - sizeof(last), sizeof(last));
    uint64_t key = first ^ (last * 0x9E3779B97F4A7C15ull) ^ (len * 0xBF58476D1CE4E5B9ull);
    LongNameEntry &e = long_cache[(key ^ (key >> 32)) & 4095];
    if (e.len == len && e.key == key && field_name(e.fid) == name) {
        return e.fid;
    }
    uint32_t id = intern_field_slow(name);
    e.key = key;
    e.len = len;
    e.fid = id;
    return id;
}

inline const std::string &field_name(uint32_t id) {
    static const std::string empty;
    auto &names = field_intern_names();
    return id < names.size() ? names[id] : empty;
}

inline ObjectShapeRegistry &object_shape_registry() {
    static ObjectShapeRegistry reg;
    return reg;
}

inline LayoutRegistry &class_layout_registry() {
    static LayoutRegistry reg;
    return reg;
}

inline HandleData::HandleData() : start_time(chrono::steady_clock::now()) {
    this->type_tag = ValueTag::Handle;
}

inline Value Value::from_raw(uint64_t raw) {
    Value val;
    val._raw = raw;
    return val;
}
inline uint64_t Value::raw_bits() const {
    return this->_raw;
}
inline Value Value::none() {
    return Value();
}
inline bool Value::fits_int48(int64_t val) {
    return val >= INT48_MIN && val <= INT48_MAX;
}
inline Value Value::make_int(int64_t val) {
    Value new_val;
    new_val._raw = NB_INT_TAG | (static_cast<uint64_t>(val) & PTR_MASK);
    return new_val;
}
inline Value Value::make_int_checked(int64_t val) {
    return fits_int48(val) ? make_int(val) : make_float(static_cast<double>(val));
}
inline Value Value::make_float(double val) {
    Value new_val;
    std::memcpy(&new_val._raw, &val, sizeof(double));
    if (NARI_UNLIKELY((new_val._raw >> 48) >= TAG_HEAP)) {
        new_val._raw = 0x7FF8000000000000ULL;
    }
    return new_val;
}
inline Value Value::make_bool(bool val) {
    Value new_val;
    new_val._raw = NB_BOOL_TAG | (val ? 1ULL : 0ULL);
    return new_val;
}
inline void GarbageCollector::clear_fast_obj_flag(HeapHeader *p) noexcept {
    if (p) {
        p->gc_fast_obj = 0;
        if (p->gc_tracked && p->gc_index < tracked_count) {
            tracked_fls[p->gc_index] &= static_cast<uint8_t>(~kGcFlagFastObj);
        }
    }
}

__attribute__((always_inline)) inline void GarbageCollector::track_new_fast(HeapHeader *p, uint32_t est) noexcept {
    if (NARI_UNLIKELY(!enabled)) {
        return;
    }
    const size_t idx = tracked_count;
    if (NARI_UNLIKELY(idx >= tracked_cap)) {
        grow_tracked();
    }
    p->gc_est = est;
    p->gc_index = idx;
    p->gc_tracked = true;
    tracked_objs[idx] = p;
    uint8_t fl = 0;
    if (p->gc_fast_obj) {
        const uint32_t fcnt = (est > sizeof(ObjectObj)) ? static_cast<uint32_t>((est - sizeof(ObjectObj)) / sizeof(Value)) : 0u;
        fl = static_cast<uint8_t>(kGcFlagFastObj | ((fcnt & 7u) << 2));
    }
    tracked_fls[idx] = fl;
    const size_t next = idx + 1;
    tracked_count = next;
    allocation_count++;
    total_allocated++;
    estimated_memory_usage += est;
    if (NARI_UNLIKELY(next >= collection_target || (memory_target > 0 && estimated_memory_usage > memory_target))) {
        trigger_collection = true;
    }
}

inline void GarbageCollector::track_sized(HeapHeader *p, uint32_t est) noexcept {
    if (NARI_UNLIKELY(!p || !enabled || p->gc_tracked)) {
        return;
    }
    const size_t idx = tracked_count;
    if (NARI_UNLIKELY(idx >= tracked_cap)) {
        grow_tracked();
    }
    p->gc_est = est;
    p->gc_index = idx;
    p->gc_tracked = true;
    tracked_objs[idx] = p;
    uint8_t fl = 0;
    if (p->gc_fast_obj) {
        const uint32_t fcnt = (est > sizeof(ObjectObj)) ? static_cast<uint32_t>((est - sizeof(ObjectObj)) / sizeof(Value)) : 0u;
        fl = static_cast<uint8_t>(kGcFlagFastObj | ((fcnt & 7u) << 2));
    }
    tracked_fls[idx] = fl;
    const size_t next = idx + 1;
    tracked_count = next;
    allocation_count++;
    total_allocated++;
    estimated_memory_usage += est;
    if (NARI_UNLIKELY(next >= collection_target || (memory_target > 0 && estimated_memory_usage > memory_target))) {
        trigger_collection = true;
    }
}

inline Value Value::make_string(std::string val) {
    Value new_val;
    auto *str = new StringObj(std::move(val));
    GarbageCollector::instance().track_sized(str, static_cast<uint32_t>(sizeof(StringObj)));
    new_val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(str);
    return new_val;
}
inline StringObj *GarbageCollector::pop_recycled_string_for(size_t len) noexcept {
    auto &bucket = (len > 22) ? recycled_strings_heap : recycled_strings;
    const size_t n = bucket.size();
    if (NARI_LIKELY(n > 0)) {
        StringObj *s = bucket[n - 1];
        if (NARI_UNLIKELY(s->cached_len != len && n >= 2)) {
            const size_t min_i = n > 4 ? n - 4 : 0;
            for (size_t i = n - 2;; --i) {
                StringObj *cand = bucket[i];
                if (cand->cached_len == len) {
                    bucket[i] = s;
                    bucket.pop_back();
                    return cand;
                }
                if (i == min_i) {
                    break;
                }
            }
        }
        bucket.pop_back();
        return s;
    }
    if (len > 22 && !recycled_strings.empty()) {
        StringObj *s = recycled_strings.back();
        recycled_strings.pop_back();
        return s;
    }
    return nullptr;
}

inline Value Value::make_string_sv(const char *data, size_t len) {
    Value new_val;
    auto &gc = GarbageCollector::instance();
    StringObj *str = gc.pop_recycled_string_for(len);
    if (NARI_LIKELY(str != nullptr)) {
        if (NARI_LIKELY(str->cached_len == len)) {
            if (len > 0) {
                std::memcpy(str->s.data(), data, len);
            }
        } else {
            str->s.assign(data, len);
            str->cached_data = str->s.data();
            str->cached_len = len;
        }
    } else {
        str = new StringObj(data, len);
    }
    gc.track_new_fast(str, static_cast<uint32_t>(sizeof(StringObj)));
    new_val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(str);
    return new_val;
}
inline Value Value::make_const_string(const std::string &val) {
    Value new_val = make_string(val);
    if (auto *str = static_cast<StringObj *>(new_val.heap_ptr())) {
        str->immutable = true;
    }
    return new_val;
}
inline Value Value::make_function(std::string name) {
    Value val;
    auto *fn = new FunctionData(std::move(name));
    GarbageCollector::instance().track(fn, GarbageCollector::TrackedType::Function);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(fn);
    return val;
}
inline Value Value::from_class_instance(ClassInstancePtr ptr) {
    Value val;
    if (ptr) {
        val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(ptr);
    }
    return val;
}
inline Value Value::make_regex(std::string pattern, std::string flags) {
    Value val;
    auto *regex = new RegexObj(std::move(pattern), std::move(flags));
    GarbageCollector::instance().track(regex, GarbageCollector::TrackedType::Unknown);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(regex);
    return val;
}
inline Value Value::make_delegate(Value target, Value handler) {
    Value val;
    auto *delegate = new DelegateData(target, handler);
    GarbageCollector::instance().track(delegate, GarbageCollector::TrackedType::Unknown);
    val._raw = NB_HEAP_TAG | reinterpret_cast<uint64_t>(delegate);
    return val;
}
inline uint16_t Value::tag_word() const {
    return static_cast<uint16_t>((_raw >> 48));
}
inline bool Value::is_none() const {
    return _raw == NB_NONE;
}
inline bool Value::is_int() const {
    return tag_word() == TAG_INT;
}
inline bool Value::is_bool() const {
    return tag_word() == TAG_BOOL;
}
inline bool Value::is_float() const {
    uint16_t t = tag_word();
    return t != TAG_HEAP && t != TAG_INT && t != TAG_BOOL && t != TAG_NONE;
}
inline bool Value::is_numeric() const {
    return is_int() || is_float();
}
inline bool Value::is_heap() const {
    return tag_word() == TAG_HEAP;
}
inline HeapHeader *Value::heap_ptr() const {
    return is_heap() ? reinterpret_cast<HeapHeader *>(_raw & PTR_MASK) : nullptr;
}
inline ValueTag Value::heap_tag() const {
    HeapHeader *p = heap_ptr();
    return p ? p->type_tag : ValueTag::String;
}
inline bool Value::is_string() const {
    return is_heap() && heap_tag() == ValueTag::String;
}
inline bool Value::is_array() const {
    return is_heap() && heap_tag() == ValueTag::Array;
}
inline bool Value::is_object() const {
    return is_heap() && heap_tag() == ValueTag::Object;
}
inline bool Value::is_function() const {
    return is_heap() && heap_tag() == ValueTag::Function;
}
inline bool Value::is_handle() const {
    return is_heap() && heap_tag() == ValueTag::Handle;
}
inline bool Value::is_class_instance() const {
    return is_heap() && heap_tag() == ValueTag::ClassInstance;
}
inline bool Value::is_regex() const {
    return is_heap() && heap_tag() == ValueTag::Regex;
}
inline bool Value::is_delegate() const {
    return is_heap() && heap_tag() == ValueTag::Delegate;
}
inline bool Value::is_bytes() const {
    return is_heap() && heap_tag() == ValueTag::Bytes;
}
inline bool Value::is_sso() const {
    return false;
}
inline uint8_t Value::sso_len() const {
    return 0;
}
inline char Value::sso_char(uint8_t) const {
    return '\0';
}
inline bool Value::is_mutable_heap_string() const {
    auto *ptr = heap_ptr();
    return ptr && ptr->type_tag == ValueTag::String && !(static_cast<StringObj *>(ptr))->immutable;
}
inline int64_t Value::get_int() const {
    int64_t val = static_cast<int64_t>((_raw & PTR_MASK));
    return (val << 16) >> 16;
}
inline uintptr_t Value::get_ptr_bits() const {
    return (uintptr_t)(_raw & PTR_MASK);
}
inline void *Value::get_ptr() const {
    return reinterpret_cast<void *>((uintptr_t)(_raw & PTR_MASK));
}
inline double Value::get_float() const {
    double d;
    uint64_t raw = _raw;
    std::memcpy(&d, &raw, sizeof(double));
    return d;
}
inline bool Value::get_bool() const {
    return (this->_raw & 1ULL) != 0;
}
inline const std::string &Value::get_string() const {
    static const std::string empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::String ? (static_cast<StringObj *>(p))->s : empty;
}
inline std::string &Value::get_string() {
    static std::string empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::String ? (static_cast<StringObj *>(p))->s : empty;
}
inline const Array &Value::get_array() const {
    static const Array empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Array ? (static_cast<ArrayObj *>(p))->v : empty;
}
inline Array &Value::get_array() {
    static Array empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Array ? (static_cast<ArrayObj *>(p))->v : empty;
}
inline const ByteArray &Value::get_bytes() const {
    static const ByteArray empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Bytes ? (static_cast<BytesObj *>(p))->v : empty;
}
inline ByteArray &Value::get_bytes() {
    static ByteArray empty;
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Bytes ? (static_cast<BytesObj *>(p))->v : empty;
}
inline ObjectObj *Value::get_obj_ptr() {
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Object ? (static_cast<ObjectObj *>(p)) : nullptr;
}
inline const ObjectObj *Value::get_obj_ptr() const {
    auto *p = heap_ptr();
    return p && p->type_tag == ValueTag::Object ? (static_cast<const ObjectObj *>(p)) : nullptr;
}
inline FunctionData &Value::get_function() {
    return *static_cast<FunctionData *>(heap_ptr());
}
inline const FunctionData &Value::get_function() const {
    return *static_cast<const FunctionData *>(heap_ptr());
}
inline HandlePtr Value::get_handle() const {
    return is_handle() ? static_cast<HandleData *>(heap_ptr()) : nullptr;
}
inline ClassInstancePtr Value::get_class_instance() const {
    return is_class_instance() ? static_cast<ClassInstance *>(heap_ptr()) : nullptr;
}
inline RegexObj *Value::get_regex() {
    return is_regex() ? static_cast<RegexObj *>(heap_ptr()) : nullptr;
}
inline const RegexObj *Value::get_regex() const {
    return is_regex() ? static_cast<const RegexObj *>(heap_ptr()) : nullptr;
}
inline DelegateData *Value::get_delegate() const {
    return is_delegate() ? static_cast<DelegateData *>(heap_ptr()) : nullptr;
}
inline void Value::set_int(int64_t v) {
    *this = make_int(v);
}
inline void Value::set_int_checked(int64_t v) {
    *this = make_int_checked(v);
}
inline void Value::set_bool(bool v) {
    *this = make_bool(v);
}
inline void Value::set_float(double v) {
    *this = make_float(v);
}
inline size_t Value::tag() const {
    if (is_none()) {
        return 0;
    }
    if (is_int()) {
        return 1;
    }
    if (is_float()) {
        return 2;
    }
    if (is_bool()) {
        return 3;
    }
    return static_cast<size_t>(heap_tag());
}
inline double Value::as_number() const {
    if (is_int()) {
        return static_cast<double>(get_int());
    }
    if (is_float()) {
        return get_float();
    }
    if (is_bool()) {
        return get_bool() ? 1.0 : 0.0;
    }
    if (is_string()) {
        const auto &s = get_string();
        if (s.empty()) {
            return 0.0;
        }
        char *end = nullptr;
        double d = std::strtod(s.c_str(), &end);
        return end == s.c_str() + s.size() && end != s.c_str() ? d : 0.0;
    }
    if (is_array()) {
        return static_cast<double>(get_array().size());
    }
    if (is_bytes()) {
        return static_cast<double>(get_bytes().size());
    }
    if (is_object()) {
        const auto *o = get_obj_ptr();
        return o ? static_cast<double>(o->field_count()) : 0.0;
    }
    return 0.0;
}
inline bool Value::as_bool() const {
    if (is_none()) {
        return false;
    }
    if (is_bool()) {
        return get_bool();
    }
    if (is_int()) {
        return get_int() != 0;
    }
    if (is_float()) {
        return get_float() != 0.0;
    }
    if (is_string()) {
        return !get_string().empty();
    }
    if (is_array()) {
        return !get_array().empty();
    }
    if (is_bytes()) {
        return !get_bytes().empty();
    }
    if (is_object()) {
        const auto *o = get_obj_ptr();
        return o && !o->is_empty();
    }
    return heap_ptr() != nullptr;
}
inline bool is_truthy(const Value &v) {
    return v.as_bool();
}
inline std::string Value::to_string(bool in_container_context) const {
#ifdef NARI_AOT_NO_INTERPRETER
    return nari_aot_value_to_string(*this, in_container_context);
#else
    if (is_int()) {
        char buf[24];
        char *p = nari_small_num::format_i64(buf, get_int());
        return std::string(buf, p);
    }
    if (is_string()) {
        const auto &s = get_string();
        if (!in_container_context) {
            return s;
        }
        std::string out = "\"";
        out += s;
        out.push_back('"');
        return out;
    }
    if (is_bool()) {
        return get_bool() ? "true" : "false";
    }
    if (is_none()) {
        return "<null>";
    }
    if (is_float()) {
        char buf[64];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), get_float());
        return ec == std::errc() ? std::string(buf, p) : std::to_string(get_float());
    }
    // `seen` tracks the ancestor container chain to prevent recursing.
    NariVec<const void *> seen;
    return to_string_impl(in_container_context, seen);
#endif
}
#ifndef NARI_AOT_NO_INTERPRETER
inline std::string Value::to_string_impl(bool in_container_context, NariVec<const void *> &seen) const {
    constexpr size_t kMaxDepth = 128; // also caps non-cyclic nesting
    if (is_none()) {
        return "<null>";
    }
    if (is_int()) {
        char buf[24];
        char *p = nari_small_num::format_i64(buf, get_int());
        return std::string(buf, p);
    }
    if (is_float()) {
        char buf[64];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), get_float());
#ifdef NARI_AOT_NO_INTERPRETER
        (void)ec;
        return std::string(buf, p);
#else
        return ec == std::errc() ? std::string(buf, p) : std::to_string(get_float());
#endif
    }
    if (is_bool()) {
        return get_bool() ? "true" : "false";
    }
    if (is_string()) {
        const auto &s = get_string();
        if (!in_container_context) {
            return s;
        }
        std::string out = "\"";
        out += s;
        out.push_back('"');
        return out;
    }
    if (is_array()) {
        const void *container_ptr = heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                return "[Circular]";
            }
        }
        if (seen.size() >= kMaxDepth) {
            return "...";
        }
        seen.push_back(container_ptr);
        std::string out = "[";
        const auto &a = get_array();
        for (size_t i = 0; i < a.size(); i++) {
            if (i) {
                out += ", ";
            }
            out += a[i].to_string_impl(true, seen);
        }
        out += "]";
        seen.pop_back();
        return out;
    }
    if (is_bytes()) {
        std::string out = "bytes([";
        const auto &b = get_bytes();
        for (size_t i = 0; i < b.size(); i++) {
            if (i) {
                out += ", ";
            }
            unsigned v = b[i];
            if (v >= 100) {
                out.push_back(static_cast<char>('0' + v / 100));
                v %= 100;
                out.push_back(static_cast<char>('0' + v / 10));
                out.push_back(static_cast<char>('0' + v % 10));
            } else if (v >= 10) {
                out.push_back(static_cast<char>('0' + v / 10));
                out.push_back(static_cast<char>('0' + v % 10));
            } else {
                out.push_back(static_cast<char>('0' + v));
            }
        }
        out += "])";
        return out;
    }
    if (is_object()) {
        const void *container_ptr = heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                return "[Circular]";
            }
        }
        // Variant values print as Name(payload)
        if (const ObjectObj *vo = get_obj_ptr()) {
            if (vo->extras && vo->extras->variant_desc != 0) {
                if (vo->extras->variant_kind == 0) {
                    return vo->extras->variant_display;
                }
                if (seen.size() >= kMaxDepth) {
                    return vo->extras->variant_display + "(...)";
                }
                seen.push_back(container_ptr);
                std::string out = vo->extras->variant_display;
                out += "(";
                out += vo->extras->lazy_payload.to_string_impl(true, seen);
                out += ")";
                seen.pop_back();
                return out;
            }
        }
        if (seen.size() >= kMaxDepth) {
            return "...";
        }
        seen.push_back(container_ptr);
        std::string out = "{";
        const auto *o = get_obj_ptr();
        bool first = true;
        if (o) {
            const size_t nfields = o->iter_field_count();
            for (size_t i = 0; i < nfields; i++) {
                const Value *v = o->iter_field_value(i);
                if (!first) {
                    out += ", ";
                }
                first = false;
                out += o->iter_field_name(i);
                out += ": ";
                out += v ? v->to_string_impl(true, seen) : Value::none().to_string_impl(true, seen);
            }
        }
        out += "}";
        seen.pop_back();
        return out;
    }
    if (is_function()) {
        std::string out = "<function ";
        out += get_function().name;
        out += ">";
        return out;
    }
    if (is_handle()) {
        return "<handle>";
    }
    if (is_class_instance()) {
        // Fields print like object fields. seen/depth stop cycles.
        auto *ci = get_class_instance();
        if (!ci) {
            return "<instance>";
        }
        const void *container_ptr = heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                return "[Circular]";
            }
        }
        if (seen.size() >= kMaxDepth) {
            return "...";
        }
        seen.push_back(container_ptr);
        std::string out = "<";
        out += ci->class_name;
        out += " instance";
        bool first = true;
        if (ci->layout) {
            for (size_t i = 0; i < ci->layout->names.size() && i < ci->field_values.size(); i++) {
                out += first ? " {" : ", ";
                first = false;
                out += ci->layout->names[i];
                out += ": ";
                out += ci->field_values[i].to_string_impl(true, seen);
            }
        }
        out += first ? ">" : "}>";
        seen.pop_back();
        return out;
    }
    if (is_regex()) {
        const auto *regex = get_regex();
        if (!regex) {
            return "/(?:)/";
        }
        std::string out = "/";
        out += regex->pattern;
        out += "/";
        out += regex->flags;
        return out;
    }
    if (is_delegate()) {
        const void *container_ptr = heap_ptr();
        for (const void *ancestor : seen) {
            if (ancestor == container_ptr) {
                return "[Circular]";
            }
        }
        if (seen.size() >= kMaxDepth) {
            return "...";
        }
        auto *d = get_delegate();
        if (!d) {
            return "<delegate>";
        }
        seen.push_back(container_ptr);
        std::string out = "<delegate ";
        out += d->target.to_string_impl(true, seen);
        out += ">";
        seen.pop_back();
        return out;
    }
    return "<unknown>";
}
#endif
inline bool Value::values_equal(const Value &a, const Value &b) {
    if (a.is_none() || b.is_none()) {
        return a.is_none() && b.is_none();
    }
    if (a.is_numeric() && b.is_numeric()) {
        const double x = a.as_number();
        const double y = b.as_number();
        if (std::isnan(x) || std::isnan(y)) {
            return false;
        }
        if (std::isinf(x) || std::isinf(y)) {
            return x == y;
        }
        return std::fabs(x - y) < 1e-12;
    }
    if (a.is_bool() || b.is_bool()) {
        return a.is_bool() && b.is_bool() && a.get_bool() == b.get_bool();
    }
    if (a.is_string() || b.is_string()) {
        return a.is_string() && b.is_string() && a.get_string() == b.get_string();
    }
    if (a.is_bytes() || b.is_bytes()) {
        if (!a.is_bytes() || !b.is_bytes()) {
            return false;
        }
        if (a._raw == b._raw) {
            return true;
        }
        const auto &x = a.get_bytes();
        const auto &y = b.get_bytes();
        return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin());
    }
    // Variant values: equal when same variant and equal payloads.
    if (a.is_object() && b.is_object()) {
        const ObjectObj *oa = a.get_obj_ptr();
        const ObjectObj *ob = b.get_obj_ptr();
        if (oa && ob && oa->extras && ob->extras && oa->extras->variant_desc != 0 && oa->extras->variant_desc == ob->extras->variant_desc) {
            return variant_payload_equal(oa->extras->lazy_payload, ob->extras->lazy_payload);
        }
    }
    return a._raw == b._raw;
}

inline bool Value::variant_payload_equal(const Value &a, const Value &b) {
    if (a.is_object() && b.is_object()) {
        const ObjectObj *oa = a.get_obj_ptr();
        const ObjectObj *ob = b.get_obj_ptr();
        if (oa && ob) {
            if (oa->extras && ob->extras && oa->extras->variant_desc != 0 && oa->extras->variant_desc == ob->extras->variant_desc) {
                return variant_payload_equal(oa->extras->lazy_payload, ob->extras->lazy_payload);
            }
            const size_t na = oa->iter_field_count();
            if (na != ob->iter_field_count()) {
                return false;
            }
            for (size_t i = 0; i < na; i++) {
                const uint32_t fid = oa->iter_field_id(i);
                const Value *va = oa->iter_field_value(i);
                const Value *vb = ob->get_field_by_id(fid);
                if (!va || !vb || !variant_payload_equal(*va, *vb)) {
                    return false;
                }
            }
            return true;
        }
    }
    if (a.is_array() && b.is_array()) {
        const auto &aa = a.get_array();
        const auto &bb = b.get_array();
        if (aa.size() != bb.size()) {
            return false;
        }
        for (size_t i = 0; i < aa.size(); i++) {
            if (!variant_payload_equal(aa[i], bb[i])) {
                return false;
            }
        }
        return true;
    }
    return values_equal(a, b);
}

// Three-way ordering, shared by <, <=, > and >=. The bytecode interpreter and the
// JIT helpers both reach the operators through this one function.
//
// Returns false when a and b have no order, and then every relational operator
// gives false. Only two values of the same class have an order. This keeps the
// operators coherent with values_equal(): if two values are ==, they are also <=
// and >=, and a value that is < another is never == to it.
//
// Numbers use the same 1e-12 tolerance as values_equal(). Without it, a pair that
// == calls equal could still report < or >.
//
// The branch order matches values_equal(). is_numeric() covers int and float only,
// so a bool never takes the numeric path.
inline bool Value::compare_ordered(const Value &a, const Value &b, int &cmp) {
    if (a.is_none() || b.is_none()) {
        if (!a.is_none() || !b.is_none()) {
            return false;
        }
        cmp = 0;
        return true;
    }
    if (a.is_int() && b.is_int()) {
        const int64_t x = a.get_int();
        const int64_t y = b.get_int();
        cmp = x < y ? -1 : (x > y ? 1 : 0);
        return true;
    }
    if (a.is_numeric() && b.is_numeric()) {
        const double x = a.as_number();
        const double y = b.as_number();
        if (std::isnan(x) || std::isnan(y)) {
            return false;
        }
        if (std::isinf(x) || std::isinf(y)) {
            cmp = x < y ? -1 : (x > y ? 1 : 0);
            return true;
        }
        cmp = std::fabs(x - y) < 1e-12 ? 0 : (x < y ? -1 : 1);
        return true;
    }
    if (a.is_bool() || b.is_bool()) {
        if (!a.is_bool() || !b.is_bool()) {
            return false;
        }
        const int x = a.get_bool() ? 1 : 0;
        const int y = b.get_bool() ? 1 : 0;
        cmp = x < y ? -1 : (x > y ? 1 : 0);
        return true;
    }
    if (a.is_string() || b.is_string()) {
        if (!a.is_string() || !b.is_string()) {
            return false;
        }
        const std::string &x = a.get_string();
        const std::string &y = b.get_string();
        cmp = x < y ? -1 : (x > y ? 1 : 0);
        return true;
    }
    if (a.is_bytes() || b.is_bytes()) {
        if (!a.is_bytes() || !b.is_bytes()) {
            return false;
        }
        const auto &x = a.get_bytes();
        const auto &y = b.get_bytes();
        const size_t n = std::min(x.size(), y.size());
        for (size_t i = 0; i < n; i++) {
            if (x[i] != y[i]) {
                cmp = x[i] < y[i] ? -1 : 1;
                return true;
            }
        }
        cmp = x.size() < y.size() ? -1 : (x.size() > y.size() ? 1 : 0);
        return true;
    }
    // Equal variants compare equal (keeps == coherent with <=/>=).
    if (a.is_object() && b.is_object()) {
        const ObjectObj *oa = a.get_obj_ptr();
        const ObjectObj *ob = b.get_obj_ptr();
        if (oa && ob && oa->extras && ob->extras && oa->extras->variant_desc != 0 && oa->extras->variant_desc == ob->extras->variant_desc &&
            variant_payload_equal(oa->extras->lazy_payload, ob->extras->lazy_payload)) {
            cmp = 0;
            return true;
        }
    }
    // Two heap values have an order only when they are the same object.
    if (a._raw == b._raw) {
        cmp = 0;
        return true;
    }
    return false;
}

inline bool Value::values_lt(const Value &a, const Value &b) {
    int cmp = 0;
    return compare_ordered(a, b, cmp) && cmp < 0;
}

inline bool Value::values_le(const Value &a, const Value &b) {
    int cmp = 0;
    return compare_ordered(a, b, cmp) && cmp <= 0;
}

inline bool Value::values_gt(const Value &a, const Value &b) {
    int cmp = 0;
    return compare_ordered(a, b, cmp) && cmp > 0;
}

inline bool Value::values_ge(const Value &a, const Value &b) {
    int cmp = 0;
    return compare_ordered(a, b, cmp) && cmp >= 0;
}

inline bool Value::values_strict_equal(const Value &a, const Value &b) {
    const uint16_t a_tag = a.tag_word();
    const uint16_t b_tag = b.tag_word();

    if (a_tag == TAG_HEAP && b_tag == TAG_HEAP) {
        if (a._raw == b._raw) {
            return true;
        }
        HeapHeader *a_heap = reinterpret_cast<HeapHeader *>(a._raw & PTR_MASK);
        HeapHeader *b_heap = reinterpret_cast<HeapHeader *>(b._raw & PTR_MASK);
        if (a_heap->type_tag == ValueTag::String && b_heap->type_tag == ValueTag::String) {
            return static_cast<StringObj *>(a_heap)->s == static_cast<StringObj *>(b_heap)->s;
        }
        if (a_heap->type_tag == ValueTag::Bytes && b_heap->type_tag == ValueTag::Bytes) {
            const auto &x = a.get_bytes();
            const auto &y = b.get_bytes();
            return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin());
        }
        return false;
    }
    if (a_tag == TAG_INT && b_tag == TAG_INT) {
        return a._raw == b._raw;
    }
    if (a.is_numeric() && b.is_numeric()) {
        return a.as_number() == b.as_number();
    }
    return a_tag == b_tag && a._raw == b._raw;
}
