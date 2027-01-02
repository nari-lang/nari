#pragma once
#include <cstdint>
// thank you for this zero318! :D

// Check for claimed MSVC compatibility
#ifdef _MSC_VER
#define MSVC_COMPAT 1
#endif
// Check for claimed GCC compatibility
#ifdef __GNUC__
#define GCC_COMPAT 1
#endif
// Check for clang specifically
#ifdef __clang__
#define CLANG_COMPAT 1
#endif

#if defined(CLANG_COMPAT) || defined(GCC_COMPAT)
#define CLANG_OR_GCC_COMPAT 1
#endif

// Use to prevent clang using MSVC workarounds just because it claims to be compatible
#if MSVC_COMPAT && !GCC_COMPAT && !CLANG_COMPAT
#define COMPILER_IS_REAL_MSVC 1
#else
#define COMPILER_IS_REAL_MSVC 0
#endif

#if COMPILER_IS_REAL_MSVC
#include <intrin.h>
#define NARI_ALWAYS_INLINE __forceinline
#define NARI_ATTR_ALWAYS_INLINE
#define NARI_ATTR_NOINLINE __declspec(noinline)
#define NARI_ATTR_COLD
#define NARI_NOESCAPE
#elif defined(CLANG_OR_GCC_COMPAT)
#define NARI_ALWAYS_INLINE inline __attribute__((always_inline))
#define NARI_ATTR_ALWAYS_INLINE __attribute__((always_inline))
#define NARI_ATTR_NOINLINE __attribute__((noinline))
#define NARI_ATTR_COLD __attribute__((cold))
#define NARI_NOESCAPE __attribute__((noescape))
#else
#define NARI_ALWAYS_INLINE inline
#define NARI_ATTR_ALWAYS_INLINE
#define NARI_ATTR_NOINLINE
#define NARI_ATTR_COLD
#define NARI_NOESCAPE
#endif

#ifndef __has_builtin
#define __has_builtin(name) 0
#endif

#if __has_builtin(__builtin_expect)
#define NARI_EXPECT __builtin_expect
#else
#define NARI_EXPECT(cond, ...) (cond)
#endif

#if __has_builtin(__builtin_unreachable)
#define unreachable __builtin_unreachable
#else
#define unreachable()
#endif

#define NARI_LIKELY(x) NARI_EXPECT(!!(x), 1)
#define NARI_UNLIKELY(x) NARI_EXPECT(!!(x), 0)

namespace nari_bits {
#if COMPILER_IS_REAL_MSVC
inline int ctz32(uint32_t x) {
    unsigned long index = 0;
    _BitScanForward(&index, x);
    return static_cast<int>(index);
}
inline int ctz64(uint64_t x) {
    unsigned long index = 0;
    _BitScanForward64(&index, x);
    return static_cast<int>(index);
}
#else
inline int ctz32(uint32_t x) {
    return __builtin_ctz(x);
}
inline int ctz64(uint64_t x) {
    return __builtin_ctzll(x);
}
#endif
} // namespace nari_bits

// Small integer formatting/parsing helpers shared by the runtime. Keeps libc++
// charconv integer template instantiations out of AOT binaries.
namespace nari_small_num {
inline char *format_u64(char *dst, uint64_t v) {
    char tmp[20];
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    while (n > 0) {
        *dst++ = tmp[--n];
    }
    return dst;
}
inline char *format_i64(char *dst, int64_t v) {
    uint64_t mag = static_cast<uint64_t>(v);
    if (v < 0) {
        *dst++ = '-';
        mag = static_cast<uint64_t>(-(v + 1)) + 1;
    }
    return format_u64(dst, mag);
}
inline bool parse_u64(const char *first, const char *last, uint64_t &out) {
    if (first >= last) {
        return false;
    }
    uint64_t v = 0;
    for (const char *p = first; p < last; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        const uint64_t d = static_cast<uint64_t>(*p - '0');
        if (v > (UINT64_MAX - d) / 10) {
            return false;
        }
        v = v * 10 + d;
    }
    out = v;
    return true;
}
inline bool parse_i64(const char *first, const char *last, int64_t &out) {
    if (first >= last) {
        return false;
    }
    bool neg = false;
    if (*first == '-') {
        neg = true;
        ++first;
        if (first >= last) {
            return false;
        }
    }
    uint64_t u = 0;
    if (!parse_u64(first, last, u)) {
        return false;
    }
    const uint64_t limit = neg ? (static_cast<uint64_t>(INT64_MAX) + 1u) : static_cast<uint64_t>(INT64_MAX);
    if (u > limit) {
        return false;
    }
    if (neg) {
        out = (u == limit) ? INT64_MIN : -static_cast<int64_t>(u);
    } else {
        out = static_cast<int64_t>(u);
    }
    return true;
}
} // namespace nari_small_num
