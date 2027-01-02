#pragma once

#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

#include "compiler_support.h"
#ifdef NARI_AOT_NO_INTERPRETER
NARI_ATTR_NOINLINE inline void *aot_vector_alloc_copy(void *old_begin, size_t count, size_t new_cap, size_t elem_size) {
    void *mem = ::operator new(new_cap * elem_size);
    if (count) {
        std::memcpy(mem, old_begin, count * elem_size);
    }
    if (old_begin) {
        ::operator delete(old_begin);
    }
    return mem;
}

NARI_ATTR_NOINLINE inline void aot_vector_free(void *begin) {
    if (begin) {
        ::operator delete(begin);
    }
}

// Minimal contiguous container for pure-native AOT runtime code.
template <typename T>
class AotVector {
  public:
    using value_type = T;
    using size_type = size_t;
    using iterator = T *;
    using const_iterator = const T *;

    AotVector() noexcept = default;
    AotVector(const AotVector &other) {
        reserve(other.size());
        for (const T &v : other) {
            emplace_back(v);
        }
    }
    AotVector(AotVector &&other) noexcept : begin_(other.begin_), end_(other.end_), cap_(other.cap_) {
        other.begin_ = other.end_ = other.cap_ = nullptr;
    }
    explicit AotVector(size_type n) {
        if (n == 0) {
            return;
        }
        T *mem = static_cast<T *>(::operator new(n * sizeof(T)));
        for (size_type i = 0; i < n; ++i) {
            new (mem + i) T();
        }
        begin_ = mem;
        end_ = mem + n;
        cap_ = end_;
    }
    AotVector(size_type n, const T &v) {
        if (n == 0) {
            return;
        }
        T *mem = static_cast<T *>(::operator new(n * sizeof(T)));
        for (size_type i = 0; i < n; ++i) {
            new (mem + i) T(v);
        }
        begin_ = mem;
        end_ = mem + n;
        cap_ = end_;
    }
    AotVector(std::initializer_list<T> init) {
        reserve(init.size());
        for (const T &v : init) {
            emplace_back(v);
        }
    }
    template <typename It, typename std::enable_if<!std::is_integral<It>::value, int>::type = 0>
    AotVector(It first, It last) {
        for (; first != last; ++first) {
            emplace_back(*first);
        }
    }
    AotVector &operator=(const AotVector &other) {
        if (this != &other) {
            AotVector copy(other);
            swap(copy);
        }
        return *this;
    }
    AotVector &operator=(AotVector &&other) noexcept {
        if (this != &other) {
            release();
            begin_ = other.begin_;
            end_ = other.end_;
            cap_ = other.cap_;
            other.begin_ = other.end_ = other.cap_ = nullptr;
        }
        return *this;
    }
    ~AotVector() {
        release();
    }

    iterator begin() {
        return begin_;
    }
    iterator end() {
        return end_;
    }
    const_iterator begin() const {
        return begin_;
    }
    const_iterator end() const {
        return end_;
    }
    size_type size() const {
        return static_cast<size_type>(end_ - begin_);
    }
    size_type capacity() const {
        return static_cast<size_type>(cap_ - begin_);
    }
    bool empty() const {
        return begin_ == end_;
    }
    T *data() {
        return begin_;
    }
    const T *data() const {
        return begin_;
    }
    T &operator[](size_type i) {
        return begin_[i];
    }
    const T &operator[](size_type i) const {
        return begin_[i];
    }
    T &back() {
        return end_[-1];
    }
    const T &back() const {
        return end_[-1];
    }
    void clear() {
        if constexpr (std::is_trivially_destructible<T>::value) {
            end_ = begin_;
            return;
        }
        while (!empty()) {
            pop_back();
        }
    }
    void swap(AotVector &other) noexcept {
        T *b = begin_;
        T *e = end_;
        T *c = cap_;
        begin_ = other.begin_;
        end_ = other.end_;
        cap_ = other.cap_;
        other.begin_ = b;
        other.end_ = e;
        other.cap_ = c;
    }
    void reserve(size_type n) {
        if (n <= capacity()) {
            return;
        }
        reallocate(n);
    }
    template <typename... Args>
    T &emplace_back(Args &&...args) {
        if (end_ == cap_) {
            reallocate(capacity() ? capacity() * 2 : 4);
        }
        T *slot = end_++;
        new (slot) T(std::forward<Args>(args)...);
        return *slot;
    }
    void push_back(const T &v) {
        emplace_back(v);
    }
    void push_back(T &&v) {
        emplace_back(std::move(v));
    }
    void pop_back() {
        --end_;
        end_->~T();
    }
    void resize(size_type n) {
        if (n < size()) {
            while (size() > n) {
                pop_back();
            }
            return;
        }
        if (n == size()) {
            return;
        }
        if (n > capacity()) {
            reserve(n);
        }
        T *target = begin_ + n;
        while (end_ < target) {
            new (end_) T();
            ++end_;
        }
    }
    void resize(size_type n, const T &v) {
        if (n < size()) {
            while (size() > n) {
                pop_back();
            }
            return;
        }
        if (n == size()) {
            return;
        }
        if (n > capacity()) {
            reserve(n);
        }
        T *target = begin_ + n;
        while (end_ < target) {
            new (end_) T(v);
            ++end_;
        }
    }
    void assign(size_type n, const T &v) {
        clear();
        if (n == 0) {
            return;
        }
        if (n > capacity()) {
            reserve(n);
        }
        T *target = begin_ + n;
        while (end_ < target) {
            new (end_) T(v);
            ++end_;
        }
    }
    template <typename It, typename std::enable_if<!std::is_integral<It>::value, int>::type = 0>
    void assign(It first, It last) {
        clear();
        for (; first != last; ++first) {
            emplace_back(*first);
        }
    }
    template <typename It>
    void insert(iterator pos, It first, It last) {
        AotVector tmp;
        const size_type offset = static_cast<size_type>(pos - begin_);
        tmp.reserve(size() + static_cast<size_type>(last - first));
        for (size_type i = 0; i < offset; ++i) {
            tmp.emplace_back(std::move((*this)[i]));
        }
        for (It it = first; it != last; ++it) {
            tmp.emplace_back(*it);
        }
        for (size_type i = offset; i < size(); ++i) {
            tmp.emplace_back(std::move((*this)[i]));
        }
        swap(tmp);
    }
    iterator erase(iterator pos) {
        pos->~T();
        for (iterator it = pos; it + 1 < end_; ++it) {
            new (it) T(std::move(it[1]));
            (it + 1)->~T();
        }
        --end_;
        return pos;
    }
    iterator erase(iterator first, iterator last) {
        const size_type count = static_cast<size_type>(last - first);
        if (count == 0) {
            return first;
        }
        iterator out = first;
        for (iterator it = last; it != end_; ++it) {
            *out = std::move(*it);
            ++out;
        }
        while (size() > static_cast<size_type>(out - begin_)) {
            pop_back();
        }
        return first;
    }

  private:
    void reallocate(size_type requested) {
        size_type new_cap = capacity() ? capacity() * 2 : 4;
        if (new_cap < requested) {
            new_cap = requested;
        }
        const size_type count = size();
        if constexpr (std::is_trivially_copyable<T>::value) {
            T *mem = static_cast<T *>(aot_vector_alloc_copy(begin_, count, new_cap, sizeof(T)));
            begin_ = mem;
            end_ = mem + count;
            cap_ = mem + new_cap;
            return;
        }
        T *mem = static_cast<T *>(::operator new(new_cap * sizeof(T)));
        for (size_type i = 0; i < count; ++i) {
            new (mem + i) T(std::move(begin_[i]));
            begin_[i].~T();
        }
        if (begin_) {
            ::operator delete(begin_);
        }
        begin_ = mem;
        end_ = mem + count;
        cap_ = mem + new_cap;
    }
    void release() {
        if constexpr (std::is_trivially_destructible<T>::value) {
            aot_vector_free(begin_);
            begin_ = end_ = cap_ = nullptr;
            return;
        }
        clear();
        if (begin_) {
            ::operator delete(begin_);
        }
        begin_ = end_ = cap_ = nullptr;
    }

    T *begin_ = nullptr;
    T *end_ = nullptr;
    T *cap_ = nullptr;
};

template <typename T>
using NariVec = AotVector<T>;
#else
template <typename T>
using NariVec = std::vector<T>;
#endif
