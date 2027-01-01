#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>

#include <unordered_set>
#include <utility>
#include <vector>

#include "aot_vector.h"
#include "ast.h"
#include "compiler_support.h"
#include "gc.h"

template <class T>
class OwnedArray;

#ifdef NARI_AOT_NO_INTERPRETER
#define VM AotContext

// Small flat map for pure-native AOT runtime metadata and globals.
template <typename K, typename V>
class AotFlatMap {
  public:
    using value_type = std::pair<K, V>;
    using iterator = typename NariVec<value_type>::iterator;
    using const_iterator = typename NariVec<value_type>::const_iterator;

    iterator begin() {
        return items_.begin();
    }
    iterator end() {
        return items_.end();
    }
    const_iterator begin() const {
        return items_.begin();
    }
    const_iterator end() const {
        return items_.end();
    }
    size_t size() const {
        return items_.size();
    }
    bool empty() const {
        return items_.empty();
    }
    void clear() {
        items_.clear();
    }
    void reserve(size_t n) {
        items_.reserve(n);
    }

    iterator find(const K &key) {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->first == key) {
                return it;
            }
        }
        return items_.end();
    }
    const_iterator find(const K &key) const {
        for (auto it = items_.begin(); it != items_.end(); ++it) {
            if (it->first == key) {
                return it;
            }
        }
        return items_.end();
    }
    V &operator[](const K &key) {
        auto it = find(key);
        if (it != items_.end()) {
            return it->second;
        }
        items_.emplace_back(key, V{});
        return items_.back().second;
    }
    template <typename... Args>
    std::pair<iterator, bool> emplace(Args &&...args) {
        items_.emplace_back(std::forward<Args>(args)...);
        auto inserted = std::prev(items_.end());
        for (auto it = items_.begin(); it != inserted; ++it) {
            if (it->first == inserted->first) {
                auto existing = it;
                items_.pop_back();
                return {existing, false};
            }
        }
        return {inserted, true};
    }
    size_t erase(const K &key) {
        auto it = find(key);
        if (it == items_.end()) {
            return 0;
        }
        items_.erase(it);
        return 1;
    }
    size_t count(const K &key) const {
        return find(key) == items_.end() ? 0 : 1;
    }

  private:
    NariVec<value_type> items_;
    // Preserve VM/AotContext field offsets stored in the generated-code ABI.
    static constexpr size_t kShadowSize = sizeof(std::unordered_map<K, V>);
    static constexpr size_t kVectorSize = sizeof(NariVec<value_type>);
    char abi_padding_[kShadowSize > kVectorSize ? kShadowSize - kVectorSize : 0] = {};
};
#endif

namespace chrono = std::chrono;

using StringMap = std::map<std::string, std::string>;

struct Value;
using Array = OwnedArray<Value>;
using ByteArray = OwnedArray<uint8_t>;

// Unrecoverable resource exhaustion.
[[noreturn]] inline void nari_oom_abort(const char *what) {
    std::fprintf(stderr, "Fatal error: out of memory (%s)\n", what);
    std::fflush(stderr);
    std::abort();
}
struct HeapHeader;
struct StringObj;
struct ArrayObj;
struct BytesObj;
struct ObjectObj;
struct FunctionData;
struct HandleData;
struct ClassInstance;
struct RegexObj;
struct DelegateData;
struct ObjectDict;
struct ObjectShape;
struct ClassLayout;

namespace nari {
namespace bytecode {
struct FunctionMeta;
class VM;
} // namespace bytecode
} // namespace nari

using Object = ObjectObj *;
using HandlePtr = HandleData *;
using ClassInstancePtr = ClassInstance *;
// Non-atomic reference-counted cell, used for closure upvalues.
//
// Process-wide pool for small, short-lived runtime allocations (single-VM execution model,
// matching HeaderPool in core_types.cpp so chunks are reused across VM threads instead of leaked).
struct SmallBufferPool {
    static constexpr std::size_t kGranule = 16; // >= sizeof(void*), so a free block can hold its link
    static constexpr std::size_t kMaxBytes = 512;
    static constexpr std::size_t kClasses = kMaxBytes / kGranule;
    static constexpr std::size_t kChunkBytes = 64 * 1024;

    void *free_list[kClasses] = {};
    char *bump = nullptr;
    char *bump_end = nullptr;
    void *chunk_list = nullptr;

    ~SmallBufferPool() noexcept {
        void *c = chunk_list;
        chunk_list = nullptr;
        for (auto &head : free_list) {
            head = nullptr;
        }
        bump = nullptr;
        bump_end = nullptr;
        while (c) {
            void *next = *reinterpret_cast<void **>(c);
            ::operator delete(c);
            c = next;
        }
    }

    // Precondition: 1 <= bytes <= kMaxBytes, giving classes 0..31.
    static std::size_t class_index(std::size_t bytes) noexcept {
        return (bytes + kGranule - 1) / kGranule - 1;
    }
    void *allocate(std::size_t bytes) {
        const std::size_t ci = class_index(bytes);
        void *&head = free_list[ci];
        if (head) {
            void *p = head;
            head = *reinterpret_cast<void **>(p);
            return p;
        }
        const std::size_t need = (ci + 1) * kGranule;
        if ((std::size_t)(bump_end - bump) < need) {
            // Abandon the tail of the current chunk (< 512 B of a 64 KiB chunk).
            char *chunk = static_cast<char *>(::operator new(kChunkBytes));
            *reinterpret_cast<void **>(chunk) = chunk_list;
            chunk_list = chunk;
            bump = chunk + kGranule;
            bump_end = chunk + kChunkBytes;
        }
        void *p = bump;
        bump += need;
        return p;
    }
    void deallocate(void *p, std::size_t bytes) noexcept {
        if (!chunk_list) {
            return;
        }
        void *&head = free_list[class_index(bytes)];
        *reinterpret_cast<void **>(p) = head;
        head = p;
    }
};
inline SmallBufferPool &small_buffer_pool() noexcept {
    static SmallBufferPool pool;
    return pool;
}

// These cells were CellRef. Script execution is single-threaded, so an atomic refcount is excessive
// The layout is part of the JIT ABI and must not change!
template <class T>
class Rc {
    struct Box {
        uint32_t n; // first member, so a Box* and a &Box::n share an address
        T v;
    };
    T *ptr = nullptr;
    uint32_t *cnt = nullptr;

    void release() noexcept {
        if (cnt && --*cnt == 0) {
            delete reinterpret_cast<Box *>(cnt);
        }
    }

  public:
    Rc() noexcept = default;
    template <class... Args>
    static Rc make(Args &&...args) {
        Box *b = new Box{1u, T(std::forward<Args>(args)...)};
        Rc r;
        r.ptr = &b->v;
        r.cnt = &b->n;
        return r;
    }
    Rc(const Rc &o) noexcept : ptr(o.ptr), cnt(o.cnt) {
        if (cnt) {
            ++*cnt;
        }
    }
    Rc(Rc &&o) noexcept : ptr(o.ptr), cnt(o.cnt) {
        o.ptr = nullptr;
        o.cnt = nullptr;
    }
    Rc &operator=(const Rc &o) noexcept {
        if (this != &o) {
            if (o.cnt) {
                ++*o.cnt;
            }
            release();
            ptr = o.ptr;
            cnt = o.cnt;
        }
        return *this;
    }
    Rc &operator=(Rc &&o) noexcept {
        if (this != &o) {
            release();
            ptr = o.ptr;
            cnt = o.cnt;
            o.ptr = nullptr;
            o.cnt = nullptr;
        }
        return *this;
    }
    ~Rc() {
        release();
    }
    void reset() noexcept {
        release();
        ptr = nullptr;
        cnt = nullptr;
    }
    T *get() const noexcept {
        return ptr;
    }
    T &operator*() const noexcept {
        return *ptr;
    }
    T *operator->() const noexcept {
        return ptr;
    }
    explicit operator bool() const noexcept {
        return ptr != nullptr;
    }
    bool operator==(const Rc &o) const noexcept {
        return ptr == o.ptr;
    }
    bool operator!=(const Rc &o) const noexcept {
        return ptr != o.ptr;
    }
};
using CellRef = Rc<Value>;

#ifdef NARI_AOT_NO_INTERPRETER
struct AotCaptureBlock {
    uint32_t refs = 1;
    uint32_t reserved = 0;
    NariVec<CellRef> cells;
};

class AotCaptures {
    AotCaptureBlock *block_ = nullptr;
    [[maybe_unused]] void *reserved_ = nullptr;

  public:
    using vector_type = NariVec<CellRef>;

    AotCaptures() noexcept = default;
    AotCaptures(const AotCaptures &other) noexcept : block_(other.block_) {
        if (block_) {
            ++block_->refs;
        }
    }
    AotCaptures(AotCaptures &&other) noexcept : block_(other.block_) {
        other.block_ = nullptr;
    }
    AotCaptures &operator=(const AotCaptures &other) noexcept {
        if (this != &other) {
            if (other.block_) {
                ++other.block_->refs;
            }
            release();
            block_ = other.block_;
        }
        return *this;
    }
    AotCaptures &operator=(AotCaptures &&other) noexcept {
        if (this != &other) {
            release();
            block_ = other.block_;
            other.block_ = nullptr;
        }
        return *this;
    }
    ~AotCaptures() {
        release();
    }

    static AotCaptures make(size_t n = 0) {
        AotCaptures result;
        result.block_ = new AotCaptureBlock();
        if (n > 0) {
            result.block_->cells.resize(n);
        }
        return result;
    }

    void reset() noexcept {
        release();
    }
    vector_type &operator*() const noexcept {
        return block_->cells;
    }
    vector_type *operator->() const noexcept {
        return &block_->cells;
    }
    vector_type *get() const noexcept {
        return block_ ? &block_->cells : nullptr;
    }
    explicit operator bool() const noexcept {
        return block_ != nullptr;
    }

  private:
    void release() noexcept {
        if (block_ && --block_->refs == 0) {
            delete block_;
        }
        block_ = nullptr;
    }
};

using CaptureVec = NariVec<CellRef>;
using CapturesList = AotCaptures;
#else
using CaptureVec = std::vector<CellRef>;
using CapturesList = std::shared_ptr<CaptureVec>;
#endif

inline CapturesList make_captures(size_t n = 0) {
#ifdef NARI_AOT_NO_INTERPRETER
    return CapturesList::make(n);
#else
    return std::make_shared<CaptureVec>(n);
#endif
}

using FuncList = std::vector<nari::FunctionPtr>;

enum class ValueTag : uint8_t {
    String = 4,
    Array = 5,
    Object = 6,
    Function = 7,
    Handle = 8,
    ClassInstance = 9,
    Regex = 10,
    Delegate = 11,
    Bytes = 12,
};

enum class JitInlineKind : int32_t {
    None = 0,
    IntAdd = 1,
    IntSub = 2,
    IntMul = 3,
    MulConst = 4,
    AddConst = 5,
    SubConst = 6,
    ClosureInc = 7,
    ClosureAddConst = 8,
    Identity = 9,
    Negate = 10,
    LT = 11,
    LE = 12,
    GT = 13,
    GE = 14,
    EQ = 15,
    NE = 16,
    Capture0 = 17,
};

inline int32_t to_int(JitInlineKind kind) {
    return static_cast<int32_t>(kind);
}

struct HeapHeader {
    // Objects are reclaimed solely by the mark-sweep GC.
    ValueTag type_tag = ValueTag::String;
    bool gc_marked = false;
    bool gc_tracked = false;
    // Set to 1 on inline-only ObjectObjs with no dict, extras, or lazy fields,
    // allowing sweep() and JIT property reads to check all invariants in byte 3.
    uint8_t gc_fast_obj = 0;
    uint32_t gc_est = 0;
    size_t gc_index = 0;
};

class HeaderPool {
  public:
    NARI_ALWAYS_INLINE void *try_pop_fast() noexcept {
        if (NARI_LIKELY(free_cur != free_beg)) {
#if defined(__GNUC__) || defined(__clang__)
            if (NARI_LIKELY(free_cur - free_beg >= 4)) {
                __builtin_prefetch(free_cur[-4], 1, 3);
                __builtin_prefetch(static_cast<char *>(free_cur[-4]) + 64, 1, 3);
            }
#endif
            return *--free_cur;
        }
        return nullptr;
    }

    NARI_ALWAYS_INLINE void *allocate(std::size_t size) {
        void *p = try_pop_fast();
        if (NARI_LIKELY(p != nullptr)) {
            return p;
        }
        return allocate_slow(size);
    }

    NARI_ALWAYS_INLINE void deallocate(void *ptr) noexcept {
        if (NARI_UNLIKELY(!ptr)) {
            return;
        }
        if (NARI_UNLIKELY(free_cur == free_cap)) {
            grow_free_stack(1);
        }
        *free_cur++ = ptr;
    }

    void reserve_free(std::size_t extra) noexcept {
        if (NARI_UNLIKELY(static_cast<std::size_t>(free_cap - free_cur) < extra)) {
            grow_free_stack(extra);
        }
    }

    NARI_ALWAYS_INLINE void **&free_cur_ref() noexcept {
        return free_cur;
    }

  private:
    void *allocate_slow(std::size_t size);
    void grow_free_stack(std::size_t extra) noexcept;
    void **free_beg = nullptr;
    void **free_cur = nullptr;
    void **free_cap = nullptr;
    char *bump = nullptr;
    char *bump_end = nullptr;
    void *chunk_list = nullptr;
};

template <class Derived>
struct PooledHeapObject {
    inline static HeaderPool pool;
    NARI_ALWAYS_INLINE static void *operator new(std::size_t sz) {
        return pool.allocate(sz);
    }
    NARI_ALWAYS_INLINE static void operator delete(void *ptr) noexcept {
        pool.deallocate(ptr);
    }
    // Keep placement-new usable (jit_layout.h probes layout with `new (buf) T{}`);
    // declaring the sized operators above would otherwise hide it.
    static void *operator new(std::size_t, void *p) noexcept {
        return p;
    };
    static void operator delete(void *, void *) noexcept {
    }
};

struct Value {
    static constexpr uint64_t NB_HEAP_TAG = 0xFFFB000000000000ULL;
    static constexpr uint64_t NB_INT_TAG = 0xFFFC000000000000ULL;
    static constexpr uint64_t NB_BOOL_TAG = 0xFFFE000000000000ULL;
    static constexpr uint64_t NB_NONE = 0xFFFF000000000000ULL;
    static constexpr uint64_t PTR_MASK = 0x0000FFFFFFFFFFFFULL;
    static constexpr uint16_t TAG_HEAP = 0xFFFB;
    static constexpr uint16_t TAG_INT = 0xFFFC;
    static constexpr uint16_t TAG_BOOL = 0xFFFE;
    static constexpr uint16_t TAG_NONE = 0xFFFF;
    static constexpr int64_t INT48_MIN = -(1LL << 47);
    static constexpr int64_t INT48_MAX = (1LL << 47) - 1;

    uint64_t _raw = NB_NONE;

    Value() = default;
    Value(const Value &o) = default;
    // Value is a NaN-boxed uint64_t with no ownership (heap lifetime is managed
    // solely by the mark-sweep GC). Moves are therefore plain copies: defaulting
    // them keeps Value trivially copyable, so std::vector growth / frame setup can
    // relocate elements with memcpy instead of an element-wise move loop.
    Value(Value &&o) noexcept = default;
    Value &operator=(const Value &o) = default;
    Value &operator=(Value &&o) noexcept = default;

    static Value from_raw(uint64_t raw);
    uint64_t raw_bits() const;

    static Value none();
    static bool fits_int48(int64_t v);
    static Value make_int(int64_t v);
    static Value make_int_checked(int64_t v);
    static Value make_float(double v);
    static Value make_bool(bool v);
    static Value make_string(std::string v);
    static Value make_string_sv(const char *data, size_t len);
    static Value make_const_string(const std::string &v);
    static Value make_array();
    static Value make_array(std::vector<Value> elements);
    static Value make_array(const Value *elements, size_t count);
    static Value make_bytes();
    static Value make_bytes(std::vector<uint8_t> elements);
    static Value make_bytes(const uint8_t *elements, size_t count);
    static Value make_object();
    static Value make_object(ObjectObj *entries);
    static Value make_function(std::string name);
    static HandlePtr make_handle_ptr();
    static Value make_handle(HandlePtr h);
    static Value from_class_instance(ClassInstancePtr p);
    static Value make_regex(std::string pattern, std::string flags);
    static Value make_delegate(Value target, Value handler);

    uint16_t tag_word() const;
    bool is_none() const;
    bool is_int() const;
    bool is_bool() const;
    bool is_float() const;
    bool is_numeric() const;
    bool is_heap() const;
    HeapHeader *heap_ptr() const;
    ValueTag heap_tag() const;
    bool is_string() const;
    bool is_array() const;
    bool is_object() const;
    bool is_function() const;
    bool is_handle() const;
    bool is_class_instance() const;
    bool is_regex() const;
    bool is_delegate() const;
    bool is_bytes() const;
    bool is_sso() const;
    uint8_t sso_len() const;
    char sso_char(uint8_t) const;
    bool is_mutable_heap_string() const;

    int64_t get_int() const;
    // Raw 48-bit payload, ZERO-extended.
    uintptr_t get_ptr_bits() const;
    void *get_ptr() const;
    double get_float() const;
    bool get_bool() const;
    const std::string &get_string() const;
    std::string &get_string();
    const Array &get_array() const;
    Array &get_array();
    const ByteArray &get_bytes() const;
    ByteArray &get_bytes();
    ObjectObj *get_obj_ptr();
    const ObjectObj *get_obj_ptr() const;
    FunctionData &get_function();
    const FunctionData &get_function() const;
    HandlePtr get_handle() const;
    ClassInstancePtr get_class_instance() const;
    RegexObj *get_regex();
    const RegexObj *get_regex() const;
    DelegateData *get_delegate() const;

    void set_int(int64_t v);
    void set_int_checked(int64_t v);
    void set_bool(bool v);
    void set_float(double v);
    size_t tag() const;

    double as_number() const;
    bool as_bool() const;
    std::string to_string(bool in_container_context = false) const;
#ifndef NARI_AOT_NO_INTERPRETER
    std::string to_string_impl(bool in_container_context, NariVec<const void *> &seen) const;
#endif
    static bool values_equal(const Value &a, const Value &b);
    // Deep payload comparison for variant equality (struct/tuple payloads).
    static bool variant_payload_equal(const Value &a, const Value &b);
    static bool values_strict_equal(const Value &a, const Value &b);
    static bool compare_ordered(const Value &a, const Value &b, int &cmp);
    static bool values_lt(const Value &a, const Value &b);
    static bool values_le(const Value &a, const Value &b);
    static bool values_gt(const Value &a, const Value &b);
    static bool values_ge(const Value &a, const Value &b);
};

static_assert(sizeof(Value) == sizeof(uint64_t), "Value must stay NaN-boxed to 8 bytes!");
// Keep Value trivially copyable for generated stack and frame operations.
static_assert(std::is_trivially_copyable<Value>::value, "Value must stay trivially copyable for memcpy relocation");

#ifdef NARI_AOT_NO_INTERPRETER
class NariStringBuilder {
    char small_[128];
    char *data_ = small_;
    size_t size_ = 0;
    size_t cap_ = sizeof(small_);

  public:
    NariStringBuilder() = default;
    ~NariStringBuilder();
    __attribute__((noinline)) void append(const char *p, size_t n);
    __attribute__((noinline)) void append(const std::string &s);
    __attribute__((noinline)) void push(char c);
    bool empty() const {
        return size_ == 0;
    }
    const char *data() const {
        return data_;
    }
    size_t size() const {
        return size_;
    }
    __attribute__((noinline)) std::string str() const;

  private:
    __attribute__((noinline)) void grow(size_t need);
};

struct AotRuntimeHooks;
extern const AotRuntimeHooks *g_aot_runtime_hooks;
void nari_aot_set_runtime_hooks(const AotRuntimeHooks *hooks);
std::string nari_aot_value_to_string(const Value &v, bool in_container_context);
#endif

// owned contiguous storage with an explicit layout shared with generated code.
template <class T>
class OwnedArray {
  public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T *;
    using const_iterator = const T *;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    T *storage_begin;
    T *storage_end;
    T *storage_capacity;

    OwnedArray() noexcept : storage_begin(empty_storage()), storage_end(storage_begin), storage_capacity(storage_begin) {
    }
    OwnedArray(const OwnedArray &other) : OwnedArray() {
        reserve(other.size());
        std::copy(other.begin(), other.end(), storage_begin);
        storage_end = storage_begin + other.size();
    }
    OwnedArray(OwnedArray &&other) noexcept : storage_begin(other.storage_begin), storage_end(other.storage_end), storage_capacity(other.storage_capacity) {
        other.reset_empty();
    }
    explicit OwnedArray(std::vector<T> elements) : OwnedArray() {
        reserve(elements.size());
        std::move(elements.begin(), elements.end(), storage_begin);
        storage_end = storage_begin + elements.size();
    }
    OwnedArray &operator=(const OwnedArray &other) {
        if (this != &other) {
            OwnedArray copy(other);
            swap(copy);
        }
        return *this;
    }
    OwnedArray &operator=(OwnedArray &&other) noexcept {
        if (this != &other) {
            release();
            storage_begin = other.storage_begin;
            storage_end = other.storage_end;
            storage_capacity = other.storage_capacity;
            other.reset_empty();
        }
        return *this;
    }
    OwnedArray &operator=(std::vector<T> elements) {
        OwnedArray replacement(std::move(elements));
        swap(replacement);
        return *this;
    }
    ~OwnedArray() noexcept {
        release();
    }

    bool empty() const noexcept {
        return storage_end == storage_begin;
    }
    size_type size() const noexcept {
        return (size_type)(storage_end - storage_begin);
    }
    size_type capacity() const noexcept {
        return (size_type)(storage_capacity - storage_begin);
    }
    T *data() noexcept {
        return storage_begin;
    }
    const T *data() const noexcept {
        return storage_begin;
    }
    iterator begin() noexcept {
        return storage_begin;
    }
    const_iterator begin() const noexcept {
        return storage_begin;
    }
    iterator end() noexcept {
        return storage_end;
    }
    const_iterator end() const noexcept {
        return storage_end;
    }
    reverse_iterator rbegin() noexcept {
        return reverse_iterator(end());
    }
    const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator(end());
    }
    reverse_iterator rend() noexcept {
        return reverse_iterator(begin());
    }
    const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator(begin());
    }
    T &operator[](size_type index) noexcept {
        return storage_begin[index];
    }
    const T &operator[](size_type index) const noexcept {
        return storage_begin[index];
    }
    T &back() noexcept {
        return storage_end[-1];
    }
    const T &back() const noexcept {
        return storage_end[-1];
    }

    void clear() noexcept {
        while (!empty()) {
            pop_back();
        }
    }
    void reserve(size_type requested) {
        if (requested <= capacity()) {
            return;
        }
        if (requested > max_size()) {
            nari_oom_abort("owned array capacity exceeds maximum size");
        }
        const size_type old_size = size();
        const size_type old_capacity = capacity();
        T *replacement = allocate_storage(requested);
        if constexpr (std::is_trivially_copyable<T>::value) {
            std::memcpy(replacement, storage_begin, old_size * sizeof(T));
        } else {
            for (size_type i = 0; i < old_size; ++i) {
                replacement[i] = std::move(storage_begin[i]);
            }
        }
        if (storage_begin != empty_storage()) {
            free_storage(storage_begin, old_capacity);
        }
        storage_begin = replacement;
        storage_end = replacement + old_size;
        storage_capacity = replacement + requested;
    }
    // Fast path for initializing a fresh, empty array of trivially-copyable/destructible
    // elements when the caller will immediately overwrite every slot [0..requested).
    NARI_ALWAYS_INLINE T *allocate_exact_uninitialized(size_type requested) {
        if (requested == 0) {
            return storage_begin;
        }
        T *p = nullptr;
        const std::size_t bytes = requested * sizeof(T);
        if constexpr (kPooled) {
            if (bytes <= SmallBufferPool::kMaxBytes) {
                p = static_cast<T *>(small_buffer_pool().allocate(bytes));
            }
        }
        if (!p) {
            p = new T[requested];
        }
        storage_begin = p;
        storage_end = p + requested;
        storage_capacity = p + requested;
        return p;
    }
    void shrink_to_fit() {
        if (size() == capacity()) {
            return;
        }
        OwnedArray replacement;
        replacement.reserve(size());
        for (T &value : *this) {
            replacement.push_back(std::move(value));
        }
        swap(replacement);
    }
    NARI_ALWAYS_INLINE void resize(size_type requested) {
        const size_type old_size = size();
        if (requested <= old_size) {
            if constexpr (std::is_trivially_destructible<T>::value) {
                storage_end = storage_begin + requested;
            } else {
                while (size() > requested) {
                    pop_back();
                }
            }
            return;
        }
        grow_to(requested);
    }
    void grow_to(size_type requested) {
        if (requested > capacity()) {
            reserve(growth_capacity(requested));
        }
        std::fill(storage_end, storage_begin + requested, T{});
        storage_end = storage_begin + requested;
    }
    void resize(size_type requested, const T &value) {
        T copy = value;
        const size_type old_size = size();
        if (requested <= old_size) {
            while (size() > requested) {
                pop_back();
            }
            return;
        }
        if (requested > capacity()) {
            reserve(growth_capacity(requested));
        }
        std::fill(storage_end, storage_begin + requested, copy);
        storage_end = storage_begin + requested;
    }
    void assign(size_type count, const T &value) {
        clear();
        resize(count, value);
    }
    void push_back(const T &value) {
        T copy = value;
        ensure_one_more();
        *storage_end++ = std::move(copy);
    }
    void push_back(T &&value) {
        ensure_one_more();
        *storage_end++ = std::move(value);
    }
    template <class... Args>
    T &emplace_back(Args &&...args) {
        ensure_one_more();
        *storage_end = T(std::forward<Args>(args)...);
        return *storage_end++;
    }
    void pop_back() noexcept {
        --storage_end;
        if constexpr (!std::is_trivially_destructible<T>::value) {
            *storage_end = T{};
        }
    }
    iterator insert(const_iterator pos, const T &value) {
        const size_type index = pos - storage_begin;
        T copy = value;
        ensure_one_more();
        std::move_backward(storage_begin + index, storage_end, storage_end + 1);
        storage_begin[index] = std::move(copy);
        ++storage_end;
        return storage_begin + index;
    }
    iterator insert(const_iterator pos, const_iterator first, const_iterator last) {
        const size_type index = pos - storage_begin;
        std::vector<T> copy(first, last);
        const size_type requested = checked_size(copy.size());
        if (requested > capacity()) {
            reserve(growth_capacity(requested));
        }
        std::move_backward(storage_begin + index, storage_end, storage_end + copy.size());
        std::move(copy.begin(), copy.end(), storage_begin + index);
        storage_end += copy.size();
        return storage_begin + index;
    }
    iterator erase(const_iterator first, const_iterator last) noexcept {
        const size_type first_index = first - storage_begin;
        const size_type removed = last - first;
        std::move(storage_begin + first_index + removed, storage_end, storage_begin + first_index);
        for (size_type i = 0; i < removed; ++i) {
            pop_back();
        }
        return storage_begin + first_index;
    }
    void swap(OwnedArray &other) noexcept {
        std::swap(storage_begin, other.storage_begin);
        std::swap(storage_end, other.storage_end);
        std::swap(storage_capacity, other.storage_capacity);
    }
    void reset_empty_without_free() noexcept {
        reset_empty();
    }

  private:
    // Only pool types that can live in raw storage and need no destructor pass;
    // anything else (e.g. CallFrame, which owns CellRefs) keeps plain new[]/delete[].
    static constexpr bool kPooled = std::is_trivially_copyable<T>::value && std::is_trivially_destructible<T>::value && alignof(T) <= 16;

    // Allocates storage for `count` elements and default-initializes every one of
    // them, exactly as `new T[count]` did. The initialization is deliberately kept:
    // capacity beyond size() is guaranteed to hold well-formed values (NB_NONE for
    // Value), and the GC and interpreter are only safe to read a stale slot because
    // of that. Only the allocation is pooled.
    static T *allocate_storage(size_type count) {
        const std::size_t bytes = count * sizeof(T);
        if constexpr (kPooled) {
            if (bytes <= SmallBufferPool::kMaxBytes) {
                T *p = static_cast<T *>(small_buffer_pool().allocate(bytes));
                std::uninitialized_fill_n(p, count, T{});
                return p;
            }
        }
        return new T[count];
    }
    static void free_storage(T *p, size_type count) noexcept {
        if constexpr (kPooled) {
            const std::size_t bytes = count * sizeof(T);
            if (bytes <= SmallBufferPool::kMaxBytes) {
                small_buffer_pool().deallocate(p, bytes);
                return;
            }
        }
        delete[] p;
    }

    static T *empty_storage() noexcept {
        static T empty;
        return &empty;
    }
    static constexpr size_type max_size() noexcept {
        return std::numeric_limits<size_type>::max() / sizeof(T);
    }
    void reset_empty() noexcept {
        storage_begin = empty_storage();
        storage_end = storage_begin;
        storage_capacity = storage_begin;
    }
    void release() noexcept {
        if (storage_begin != empty_storage()) {
            free_storage(storage_begin, capacity());
        }
    }
    size_type checked_size(size_type added) const {
        if (added > max_size() - size()) {
            nari_oom_abort("owned array size exceeds maximum size");
        }
        return size() + added;
    }
    size_type growth_capacity(size_type requested) const {
        if (requested > max_size()) {
            nari_oom_abort("owned array capacity exceeds maximum size");
        }
        size_type grown = capacity() ? capacity() + capacity() / 2 : 4;
        if (grown < capacity() || grown > max_size()) {
            grown = max_size();
        }
        return std::max(requested, grown);
    }
    NARI_ALWAYS_INLINE void ensure_one_more() {
        if (NARI_UNLIKELY(storage_end == storage_capacity)) {
            grow_for_one_more();
        }
    }
    void grow_for_one_more() {
        reserve(growth_capacity(checked_size(1)));
    }
};

static_assert(std::is_standard_layout<Array>::value, "Array layout is part of the JIT ABI");
static_assert(std::is_standard_layout<ByteArray>::value, "ByteArray layout is part of the JIT ABI");

struct StringObj : HeapHeader, PooledHeapObject<StringObj> {
    std::string s;
    const char *cached_data = nullptr;
    size_t cached_len = 0;
    mutable uint32_t field_id = UINT32_MAX;
    mutable const ObjectShape *cached_shape = nullptr;
    mutable uint32_t cached_slot = 0;
    bool immutable = false;
    NARI_ALWAYS_INLINE void invalidate_field_cache() const noexcept {
        field_id = UINT32_MAX;
        cached_shape = nullptr;
        cached_slot = 0;
    }
    StringObj() : cached_data(s.data()), cached_len(0) {
        type_tag = ValueTag::String;
    }
    explicit StringObj(std::string v) : s(std::move(v)), cached_data(s.data()), cached_len(s.size()) {
        type_tag = ValueTag::String;
    }
    StringObj(const char *data, size_t len) : s(data, len), cached_data(s.data()), cached_len(len) {
        type_tag = ValueTag::String;
    }
    // StringObj is by far the most churned heap object (toString / split tokens / concat temps).
    // Every make_string() does one new StringObj and the GC sweep one delete.
    // The PooledHeapObject free-list recycles just the fixed-size header block
};

struct BytesObj : HeapHeader {
    ByteArray v;
    BytesObj() {
        type_tag = ValueTag::Bytes;
    }
};

struct ArrayObj : HeapHeader, PooledHeapObject<ArrayObj> {
    Array v;
    std::unique_ptr<ObjectObj> properties;
    ArrayObj();
    ~ArrayObj();
    const Value *get_property(const std::string &name) const noexcept;
    bool has_property(const std::string &name) const noexcept;
    void set_property(const std::string &name, Value value);
    // Header free-list pool (see PooledHeapObject in core_types.cpp).
    // Only the fixed-size header block is recycled.
    // The owned array storage is constructed/destructed normally.
};

uint32_t intern_field(const std::string &name);
const std::string &field_name(uint32_t id);

inline const std::string &field_name(uint32_t id);

struct ObjectShape {
    NariVec<uint32_t> field_ids;
#ifdef NARI_AOT_NO_INTERPRETER
    mutable AotFlatMap<uint32_t, const ObjectShape *> transitions;
#else
    mutable std::unordered_map<uint32_t, const ObjectShape *> transitions;
#endif
    uint64_t field_mask = 0;
    // Lazily populated by JSON.stringify/parse: packed key prefix arena with offset/len slices.
    struct JsonKeySlice {
        uint32_t off;
        uint32_t len;
    };
    mutable std::string json_key_arena;
    mutable NariVec<JsonKeySlice> json_key_slices;
    // Lazily populated by JSON.parse: 0 = unknown, 1 = all keys safe for raw memcmp, 2 = has special chars.
    mutable uint8_t json_keys_clean = 0;

    static constexpr uint32_t NoSlot = UINT32_MAX;

    const std::string &name_at(size_t slot) const {
        return field_name(field_ids[slot]);
    }
    NARI_ALWAYS_INLINE uint32_t slot_of(uint32_t fid) const noexcept {
        if ((field_mask & (uint64_t{1} << (fid & 63))) == 0) {
            return NoSlot;
        }
        const size_t n = field_ids.size();
        const uint32_t *ids = field_ids.data();
        for (size_t i = 0; i < n; i++) {
            if (ids[i] == fid) {
                return static_cast<uint32_t>(i);
            }
        }
        return NoSlot;
    }
};

class ObjectShapeRegistry {
  public:
    ObjectShapeRegistry();
    const ObjectShape *empty_shape() const;
    const ObjectShape *extend(const ObjectShape *base, uint32_t fid);

  private:
    const ObjectShape *empty = nullptr;
    NariVec<std::unique_ptr<ObjectShape>> shapes;
};

#ifndef NARI_AOT_NO_INTERPRETER
std::unordered_map<std::string, uint32_t> &field_intern_map();
#endif
NariVec<std::string> &field_intern_names();
ObjectShapeRegistry &object_shape_registry();

void delete_object_dict(ObjectDict *p) noexcept;

// Cold rare fields for ObjectObj (FFI managed structs and lazy Result methods).
// Lazily allocated and slab-pooled so ordinary objects stay small (~96B vs ~192B)
// and avoid constructing/destroying std::string, std::vector, and shared_ptr.
struct ObjectExtras : PooledHeapObject<ObjectExtras> {
    using LazyFieldFactory = Value (*)(void *, const ObjectObj *, uint32_t);
    using LazyFieldInvoker = bool (*)(void *, const ObjectObj *, uint32_t, const Value *, size_t, Value &);

    std::string native_struct_type;
    NariVec<uint8_t> native_struct_storage;
    void *lazy_field_context = nullptr;
    LazyFieldFactory lazy_field_factory = nullptr;
    LazyFieldInvoker lazy_field_invoker = nullptr;
    Value lazy_payload;
    // Enum variant state: 1-based descriptor id, 0 = not a variant.
    uint16_t variant_desc = 0;
    std::string variant_display; // variant name
    uint8_t variant_kind = 0;    // payload kind (0 unit, 1 single, 2 tuple, 3 struct)
    CapturesList lazy_captures;
};

struct ObjectObj : HeapHeader, PooledHeapObject<ObjectObj> {
    using LazyFieldFactory = ObjectExtras::LazyFieldFactory;
    using LazyFieldInvoker = ObjectExtras::LazyFieldInvoker;
    static constexpr size_t kDictModeThreshold = 64;
    static constexpr size_t kInlineFieldCap = 6;

    const ObjectShape *shape = nullptr;
    // inline fields share cache line 0 with the header and shape
    alignas(Value) mutable unsigned char inline_fields_raw[sizeof(Value) * kInlineFieldCap];
    mutable Array fields;
    mutable uint64_t lazy_field_mask = 0;
    ObjectDict *dict = nullptr;
    mutable ObjectExtras *extras = nullptr;
    uint32_t shape_version = 0;
    bool frozen = false;
    bool dict_mode = false;
    bool inline_fields_active = false;
    NARI_ALWAYS_INLINE Value *inline_fields_ptr() const noexcept {
        return reinterpret_cast<Value *>(inline_fields_raw);
    }

    ObjectObj();
    explicit ObjectObj(const ObjectShape *s) noexcept : shape(s) {
        type_tag = ValueTag::Object;
    }
    // Fast constructor for shape-cached object literals with <= kInlineFieldCap fields.
    ObjectObj(const ObjectShape *s, uint32_t inline_count) noexcept : shape(s), shape_version(inline_count), inline_fields_active(true) {
        type_tag = ValueTag::Object;
        gc_fast_obj = 1;
        Value *base = inline_fields_ptr();
        fields.storage_begin = base;
        fields.storage_end = base + inline_count;
        fields.storage_capacity = base + kInlineFieldCap;
    }
    ~ObjectObj() {
        gc_fast_obj = 0;
        if (inline_fields_active) {
            fields.reset_empty_without_free();
            inline_fields_active = false;
        }
        if (NARI_UNLIKELY(dict != nullptr)) {
            delete_object_dict(dict);
            dict = nullptr;
        }
        if (NARI_UNLIKELY(extras != nullptr)) {
            delete extras;
        }
    }
    NARI_ALWAYS_INLINE Value *init_fields_uninitialized(uint32_t count) {
        if (inline_fields_active) {
            fields.reset_empty_without_free();
            inline_fields_active = false;
        } else if (NARI_UNLIKELY(fields.capacity() > 0)) {
            fields.clear();
        }
        if (NARI_LIKELY(count <= kInlineFieldCap)) {
            Value *base = inline_fields_ptr();
            fields.storage_begin = base;
            fields.storage_end = base + count;
            fields.storage_capacity = base + kInlineFieldCap;
            inline_fields_active = true;
            if (!dict && !extras && lazy_field_mask == 0) {
                gc_fast_obj = 1;
            } else {
                GarbageCollector::instance().clear_fast_obj_flag(this);
            }
            return base;
        }
        GarbageCollector::instance().clear_fast_obj_flag(this);
        return fields.allocate_exact_uninitialized(count);
    }
    void detach_inline_fields_for_grow(size_t new_cap) {
        GarbageCollector::instance().clear_fast_obj_flag(this);
        if (!inline_fields_active) {
            if (new_cap > fields.capacity()) {
                fields.reserve(new_cap);
            }
            return;
        }
        const size_t n = fields.size();
        fields.reset_empty_without_free();
        inline_fields_active = false;
        fields.reserve(std::max(new_cap, n));
        Value *base = inline_fields_ptr();
        for (size_t i = 0; i < n; ++i) {
            fields.storage_begin[i] = base[i];
        }
        fields.storage_end = fields.storage_begin + n;
    }
    ObjectExtras &ensure_extras() const {
        GarbageCollector::instance().clear_fast_obj_flag(const_cast<ObjectObj *>(this));
        if (!extras) {
            extras = new ObjectExtras();
        }
        return *extras;
    }
    // Header free-list pool (see PooledHeapObject in core_types.cpp).
    // Only the fixed-size header block is recycled
    std::vector<std::string> get_keys() const;
    size_t iter_field_count() const noexcept;
    uint32_t iter_field_id(size_t i) const noexcept;
    const std::string &iter_field_name(size_t i) const noexcept;
    const Value *iter_field_value(size_t i) const;
    Value *get_field(const std::string &name) noexcept;
    const Value *get_field(const std::string &name) const noexcept;
    // Lookup by a pre-interned field id, skipping the per-call intern_field() string hash.
    Value *get_field_by_id(uint32_t fid) noexcept;
    const Value *get_field_by_id(uint32_t fid) const noexcept;
    Value *materialize_lazy_field(uint32_t slot) const;
    void clear_lazy_field(uint32_t slot) noexcept;
    bool invoke_lazy_field(uint32_t slot, const Value *args, size_t argc, Value &result);
    void promote_to_dict_mode();
    void set_field(const std::string &name, Value val);
    void set_field_by_id(uint32_t fid, Value val);
    bool has_field(const std::string &name) const noexcept;
    bool has_field_by_id(uint32_t fid) const noexcept;
    bool dict_has_cached(StringObj *sk) const noexcept;
    const Value *dict_get_cached(StringObj *sk) const noexcept;
    void dict_set_cached(StringObj *sk, Value val);
    const NariVec<Value> &dict_values() const noexcept;
    bool is_empty() const noexcept;
    size_t field_count() const noexcept;
    bool is_managed_native_struct() const noexcept {
        return extras != nullptr && !extras->native_struct_type.empty() && !extras->native_struct_storage.empty();
    }
};

// Native implementations shared by standard Result/Option/Error variant methods.
enum class BuiltinVariantMethod : uint16_t {
    None = 0,
    ResultIsOk = 1,
    ResultIsErr,
    ResultExpect,
    ResultUnwrap,
    ResultUnwrapOr,
    ResultUnwrapErr,
    ResultMap,
    ResultMapErr,
    ResultAndThen,
    ResultOrElse,
    OptionIsSome,
    OptionIsNone,
    OptionExpect,
    OptionUnwrap,
    OptionUnwrapOr,
    OptionMap,
    OptionAndThen,
    OptionOrElse,
    OptionFilter,
    ErrorMessage,
};

struct FunctionData : HeapHeader, PooledHeapObject<FunctionData> {
    // JIT call-path hot set, attempted to be ordered to minimise cache lines touched per call
    nari::bytecode::FunctionMeta *jit_meta = nullptr;
    // Lazily resolved on first call; mutable so const call paths can populate the cache.
    mutable int32_t jit_func_idx = -1;
    uint32_t jit_locals_count = 0;
    CaptureVec *jit_captures_raw = nullptr;
    Value *jit_capture0_raw = nullptr;
    Value *jit_capture1_raw = nullptr;
    Value *jit_capture2_raw = nullptr;
    JitInlineKind jit_inline_kind = JitInlineKind::None;
    // mirrored FunctionMeta scalars (see #17): only valid when jit_meta != nullptr.
    uint8_t jit_param_count = 0;
    int8_t jit_rest_param_index = -1;
    // 1-based index into ScriptRuntime::jit_builtin_table(); 0 == not a builtin.
    uint16_t jit_builtin_id = 0;
    // Enum variant ctor: 1-based variant descriptor id, 0 = not a variant ctor.
    uint16_t variant_id = 0;
    int64_t jit_inline_imm = 0;

    // cold
    uint16_t variant_method_id = 0; // BuiltinVariantMethod code, 0 == ordinary function

    // Direct native variant-method entry point so non-enum programs do not
    // link the variant-method implementation.
    Value (*variant_method_fn)(nari::bytecode::VM *, uint16_t, const Value &, const Value *, size_t) = nullptr;
    std::string name;
    CapturesList captures;
    // Callable values may carry fields of their own.
    std::unique_ptr<ObjectObj> properties;
    void cache_jit_captures() {
        jit_captures_raw = captures.get();
        jit_capture0_raw = captures && !captures->empty() ? (*captures)[0].get() : nullptr;
        jit_capture1_raw = captures && captures->size() > 1 ? (*captures)[1].get() : nullptr;
        jit_capture2_raw = captures && captures->size() > 2 ? (*captures)[2].get() : nullptr;
    }
    // Pre-resolved runtime builtin member-function pointer for global builtins (toString, toNumber, etc.).

    FunctionData() {
        type_tag = ValueTag::Function;
    }
    explicit FunctionData(std::string n) : name(std::move(n)) {
        type_tag = ValueTag::Function;
    }
    ObjectObj *ensure_properties();
    const Value *get_property(const std::string &name) const noexcept;
    void set_property(const std::string &name, Value val);
    // the callers all have an interned field id memoized already (VM::field_id_for_name / method_field_ids / StringObj::field_id)
    const Value *get_property_by_id(uint32_t fid) const noexcept;
    void set_property_by_id(uint32_t fid, Value val);

    // `fn.length` lives here rather than in `properties`.
    static bool is_length_name(const std::string &name) noexcept {
        return name.size() == 6 && name == "length";
    }
    Value int_length = Value::none();

    // use this instead of reading `properties` directly, because a set `length` lives in int_length and is absent there.
    bool has_property(const std::string &name) const noexcept {
        return get_property(name) != nullptr;
    }
    std::vector<std::string> property_keys() const;
};

struct ClassLayout {
    std::vector<std::string> names;
    std::unordered_map<std::string, uint32_t> index;
    std::unordered_set<std::string> private_fields;
};

using LayoutRegistry = std::unordered_map<std::string, ClassLayout>;

LayoutRegistry &class_layout_registry();

struct ClassInstance : HeapHeader, PooledHeapObject<ClassInstance> {
    static constexpr size_t kInlineFieldCap = 6;
    // place layout and inline fields in the first cache line
    const ClassLayout *layout = nullptr;
    alignas(8) mutable uint8_t inline_fields_raw[kInlineFieldCap * sizeof(uint64_t)];
    std::string class_name;
    Array field_values;
    bool inline_fields_active = false;

    NARI_ALWAYS_INLINE Value *inline_fields_ptr() const noexcept {
        return reinterpret_cast<Value *>(inline_fields_raw);
    }
    NARI_ALWAYS_INLINE void init_fields(size_t count) {
        if (inline_fields_active) {
            field_values.reset_empty_without_free();
            inline_fields_active = false;
        }
        if (NARI_LIKELY(count <= kInlineFieldCap)) {
            Value *base = inline_fields_ptr();
            field_values.storage_begin = base;
            field_values.storage_end = base + count;
            field_values.storage_capacity = base + kInlineFieldCap;
            inline_fields_active = true;
            for (size_t i = 0; i < count; ++i) {
                base[i] = Value::none();
            }
        } else {
            field_values.clear();
            field_values.resize(count, Value::none());
        }
    }
    ~ClassInstance() {
        if (inline_fields_active) {
            field_values.reset_empty_without_free();
            inline_fields_active = false;
        }
    }

    explicit ClassInstance(std::string cn);
    Value *get_field(const std::string &name) noexcept;
    const Value *get_field(const std::string &name) const noexcept;
};

struct RegexObj : HeapHeader {
    std::string pattern;
    std::string flags;
    RegexObj(std::string p, std::string f) : pattern(std::move(p)), flags(std::move(f)) {
        type_tag = ValueTag::Regex;
    }
};

// wraps a target value with a handler object whose
// optional get/set/has/call fields intercept the corresponding operations.
struct DelegateData : HeapHeader {
    Value target;
    Value handler;
    // delegate_trap() resolution cache
    const ObjectShape *trap_shape = nullptr;
    int32_t trap_slots[4] = {-1, -1, -1, -1};
    uint64_t trap_fn_raw[4] = {0, 0, 0, 0};
    void *trap_fast_entry[4] = {nullptr, nullptr, nullptr, nullptr};
    bool trap_call_no_escape = false;
    DelegateData(Value t, Value h) : target(t), handler(h) {
        type_tag = ValueTag::Delegate;
    }
};

struct HandleData : HeapHeader {
    enum State {
        Running,
        Completed,
        Failed
    };
    State state = Running;
    Value result;
    Value error;
    chrono::steady_clock::time_point start_time;
    chrono::steady_clock::time_point end_time;

    HandleData();
};

struct IntervalData {
    int64_t id = 0;
    Value callback;
    int64_t interval_ms = 0;
    chrono::steady_clock::time_point next_fire;
};

#include "core_types_inline.h"
