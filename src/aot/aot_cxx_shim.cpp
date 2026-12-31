// Minimal libc++ runtime replacements for pure-native AOT binaries.
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <pthread.h>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <time.h>
#include <typeinfo>
#include <unistd.h>

namespace std {
inline namespace __1 {

template basic_string<char> operator+ <char, char_traits<char>, allocator<char>>(const char *, const basic_string<char> &);

// string numeric formatting

static void aot_write_uint(char *buf, size_t &pos, uint64_t value) {
    char tmp[24];
    int n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (value % 10));
        value /= 10;
    } while (value != 0);
    while (n > 0) {
        buf[pos++] = tmp[--n];
    }
}

static std::string aot_to_string_u64(uint64_t v) {
    char buf[24];
    size_t pos = 0;
    aot_write_uint(buf, pos, v);
    return std::string(buf, pos);
}

static std::string aot_to_string_i64(int64_t v) {
    char buf[24];
    size_t pos = 0;
    uint64_t mag = static_cast<uint64_t>(v);
    if (v < 0) {
        buf[pos++] = '-';
        mag = static_cast<uint64_t>(-(v + 1)) + 1;
    }
    aot_write_uint(buf, pos, mag);
    return std::string(buf, pos);
}

static std::string aot_to_string_fixed(double v) {
    char buf[160];
    int n = std::snprintf(buf, sizeof(buf), "%f", v);
    if (n < 0) {
        return std::string();
    }
    if (static_cast<size_t>(n) < sizeof(buf)) {
        return std::string(buf, static_cast<size_t>(n));
    }
    std::string out(static_cast<size_t>(n), '\0');
    std::snprintf(out.data(), out.size() + 1, "%f", v);
    return out;
}

string to_string(int v) {
    return aot_to_string_i64(v);
}
string to_string(unsigned v) {
    return aot_to_string_u64(v);
}
string to_string(long v) {
    return aot_to_string_i64(v);
}
string to_string(unsigned long v) {
    return aot_to_string_u64(v);
}
string to_string(long long v) {
    return aot_to_string_i64(v);
}
string to_string(unsigned long long v) {
    return aot_to_string_u64(v);
}
string to_string(float v) {
    return aot_to_string_fixed(static_cast<double>(v));
}
string to_string(double v) {
    return aot_to_string_fixed(v);
}
string to_string(long double v) {
    return aot_to_string_fixed(static_cast<double>(v));
}

// Shortest-roundtrip general formatting used by to_chars(double).
static double aot_parse_double(const char *s, size_t n, char *buf, size_t cap) {
    if (n + 1 > cap) {
        return 0.0;
    }
    std::memcpy(buf, s, n);
    buf[n] = '\0';
    return std::strtod(buf, nullptr);
}

static void aot_format_finite_double(double abs_v, char *first, char *last, to_chars_result &res) {
    char ebuf[64];
    char digits[24];
    size_t ndigits = 0;
    int exp10 = 0;
    bool found = false;
    char parse_buf[80];
    for (int p = 1; p <= 17; ++p) {
        int n = std::snprintf(ebuf, sizeof(ebuf), "%.*e", p - 1, abs_v);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(ebuf)) {
            break;
        }
        if (aot_parse_double(ebuf, static_cast<size_t>(n), parse_buf, sizeof(parse_buf)) == abs_v) {
            // extract digits and exponent from "d.ddddde+XX".
            ndigits = 0;
            const char *e = nullptr;
            for (int i = 0; i < n; ++i) {
                char c = ebuf[i];
                if (c == 'e' || c == 'E') {
                    e = ebuf + i + 1;
                    break;
                }
                if (c >= '0' && c <= '9') {
                    if (ndigits < sizeof(digits)) {
                        digits[ndigits++] = c;
                    }
                }
            }
            if (e) {
                exp10 = std::atoi(e);
            }
            while (ndigits > 1 && digits[ndigits - 1] == '0') {
                --ndigits;
            }
            found = true;
            break;
        }
    }
    if (!found) {
        int n = std::snprintf(ebuf, sizeof(ebuf), "%.17g", abs_v);
        if (n < 0) {
            n = 0;
        }
        char *p = first;
        for (int i = 0; i < n && p < last; ++i) {
            *p++ = ebuf[i];
        }
        res.ptr = p;
        res.ec = p == last && n > 0 ? std::errc::value_too_large : std::errc();
        return;
    }

    // Build fixed and scientific candidates
    char fixed[96];
    size_t flen = 0;
    int pos = exp10 + 1;
    if (pos <= 0) {
        fixed[flen++] = '0';
        fixed[flen++] = '.';
        for (int i = 0; i < -pos && flen + 1 < sizeof(fixed); ++i) {
            fixed[flen++] = '0';
        }
        for (size_t i = 0; i < ndigits && flen + 1 < sizeof(fixed); ++i) {
            fixed[flen++] = digits[i];
        }
    } else if (static_cast<size_t>(pos) >= ndigits) {
        // For integral values, fixed notation prints the exact integer digits
        // of the double rather than zero-padding the shortest rounded digits.
        bool integral = abs_v >= 4503599627370496.0;
        if (!integral && abs_v < 18446744073709551616.0) {
            integral = abs_v == static_cast<double>(static_cast<uint64_t>(abs_v));
        }
        if (integral) {
            int n = std::snprintf(fixed, sizeof(fixed), "%.0f", abs_v);
            if (n > 0 && static_cast<size_t>(n) < sizeof(fixed)) {
                flen = static_cast<size_t>(n);
            } else {
                flen = 0;
            }
        }
        if (flen == 0) {
            for (size_t i = 0; i < ndigits && flen + 1 < sizeof(fixed); ++i) {
                fixed[flen++] = digits[i];
            }
            for (size_t i = ndigits; i < static_cast<size_t>(pos) && flen + 1 < sizeof(fixed); ++i) {
                fixed[flen++] = '0';
            }
        }
    } else {
        for (int i = 0; i < pos && flen + 1 < sizeof(fixed); ++i) {
            fixed[flen++] = digits[i];
        }
        fixed[flen++] = '.';
        for (size_t i = static_cast<size_t>(pos); i < ndigits && flen + 1 < sizeof(fixed); ++i) {
            fixed[flen++] = digits[i];
        }
    }

    char sci[96];
    size_t slen = 0;
    sci[slen++] = digits[0];
    if (ndigits > 1) {
        sci[slen++] = '.';
        for (size_t i = 1; i < ndigits && slen + 8 < sizeof(sci); ++i) {
            sci[slen++] = digits[i];
        }
    }
    sci[slen++] = 'e';
    int ae = exp10 < 0 ? -exp10 : exp10;
    sci[slen++] = exp10 < 0 ? '-' : '+';
    if (ae < 10) {
        sci[slen++] = '0';
    }
    char eb[8];
    int en = 0;
    do {
        eb[en++] = static_cast<char>('0' + (ae % 10));
        ae /= 10;
    } while (ae != 0);
    while (en > 0 && slen < sizeof(sci)) {
        sci[slen++] = eb[--en];
    }

    const char *src = flen <= slen ? fixed : sci;
    size_t len = flen <= slen ? flen : slen;
    if (static_cast<size_t>(last - first) < len) {
        res.ptr = last;
        res.ec = std::errc::value_too_large;
        return;
    }
    std::memcpy(first, src, len);
    res.ptr = first + len;
    res.ec = std::errc();
}

static to_chars_result aot_to_chars_double(char *first, char *last, double value) {
    to_chars_result res{first, std::errc()};
    if (std::isnan(value)) {
        if (last - first < 3) {
            res.ptr = last;
            res.ec = std::errc::value_too_large;
            return res;
        }
        std::memcpy(first, "nan", 3);
        res.ptr = first + 3;
        return res;
    }
    bool neg = std::signbit(value);
    double av = neg ? -value : value;
    if (neg) {
        if (first == last) {
            res.ptr = last;
            res.ec = std::errc::value_too_large;
            return res;
        }
        *first++ = '-';
    }
    if (std::isinf(av)) {
        if (last - first < 3) {
            res.ptr = last;
            res.ec = std::errc::value_too_large;
            return res;
        }
        std::memcpy(first, "inf", 3);
        res.ptr = first + 3;
        return res;
    }
    if (av == 0.0) {
        if (first == last) {
            res.ptr = last;
            res.ec = std::errc::value_too_large;
            return res;
        }
        *first++ = '0';
        res.ptr = first;
        return res;
    }
    aot_format_finite_double(av, first, last, res);
    return res;
}

to_chars_result to_chars(char *first, char *last, double value) {
    return aot_to_chars_double(first, last, value);
}
to_chars_result to_chars(char *first, char *last, float value) {
    return aot_to_chars_double(first, last, static_cast<double>(value));
}
to_chars_result to_chars(char *first, char *last, long double value) {
    return aot_to_chars_double(first, last, static_cast<double>(value));
}

// hash table helpers

size_t __hash_memory(const void *__attribute__((noescape)) ptr, size_t n) noexcept {
    const unsigned char *p = static_cast<const unsigned char *>(ptr);
    // FNV-1a 64 -> size_t; consistent within the process.
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return static_cast<size_t>(h);
}

static bool aot_is_prime(size_t n) {
    if (n < 2) {
        return false;
    }
    if ((n & 1) == 0) {
        return n == 2;
    }
    for (size_t d = 3; d <= n / d; d += 2) {
        if (n % d == 0) {
            return false;
        }
    }
    return true;
}

size_t __next_prime(size_t n) {
    if (n <= 2) {
        return 2;
    }
    if ((n & 1) == 0) {
        ++n;
    }
    while (!aot_is_prime(n)) {
        n += 2;
    }
    return n;
}

// shared_ptr control block out-of-line methods
__shared_count::~__shared_count() {
}
__shared_weak_count::~__shared_weak_count() {
}

void __shared_weak_count::__release_weak() noexcept {
    if (__atomic_sub_fetch(&__shared_weak_owners_, 1, __ATOMIC_ACQ_REL) == -1) {
        __on_zero_shared_weak();
    }
}

const void *__shared_weak_count::__get_deleter(const type_info &) const noexcept {
    return nullptr;
}

void __libcpp_verbose_abort(const char *format, ...) noexcept {
    va_list ap;
    va_start(ap, format);
    std::vfprintf(stderr, format, ap);
    va_end(ap);
    std::fputc('\n', stderr);
    std::abort();
}

// clock / thread
namespace chrono {
steady_clock::time_point steady_clock::now() noexcept {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
    return steady_clock::time_point(steady_clock::duration(ns));
}
} // namespace chrono

namespace this_thread {
void sleep_for(const chrono::nanoseconds &ns) {
    int64_t count = ns.count();
    if (count <= 0) {
        return;
    }
    struct timespec req {};
    req.tv_sec = static_cast<time_t>(count / 1000000000LL);
    req.tv_nsec = static_cast<long>(count % 1000000000LL);
    while (nanosleep(&req, &req) != 0) {
        if (errno != EINTR) {
            break;
        }
    }
}
} // namespace this_thread

// random_device
static uint64_t aot_rng_next() {
    static thread_local uint64_t state = [] {
        struct timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t s = static_cast<uint64_t>(ts.tv_sec) * 1000000007ULL ^ static_cast<uint64_t>(ts.tv_nsec);
        s ^= reinterpret_cast<uintptr_t>(&s);
        return s ? s : 0x9e3779b97f4a7c15ULL;
    }();
    state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

random_device::random_device(const string &) {
}
random_device::~random_device() {
}
random_device::result_type random_device::operator()() {
    return static_cast<result_type>(aot_rng_next());
}
double random_device::entropy() const noexcept {
    return 32.0;
}

// system_clock
namespace chrono {
system_clock::time_point system_clock::now() noexcept {
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t us = static_cast<int64_t>(ts.tv_sec) * 1000000LL + static_cast<int64_t>(ts.tv_nsec / 1000);
    return time_point(duration(us));
}
time_t system_clock::to_time_t(const time_point &t) noexcept {
    return static_cast<time_t>(t.time_since_epoch().count() / 1000000LL);
}
system_clock::time_point system_clock::from_time_t(time_t t) noexcept {
    return time_point(duration(static_cast<int64_t>(t) * 1000000LL));
}
} // namespace chrono

// error categories
error_category::~error_category() noexcept {
}

error_condition error_category::default_error_condition(int ev) const noexcept {
    return error_condition(ev, *this);
}

bool error_category::equivalent(int code, const error_condition &condition) const noexcept {
    return default_error_condition(code) == condition;
}

bool error_category::equivalent(const error_code &code, int condition) const noexcept {
    return code.category() == *this && code.value() == condition;
}

static const char *aot_strerror_copy(int ev, char *buf, size_t cap) {
    buf[0] = '\0';
    const char *msg = std::strerror(ev);
    if (msg) {
        std::snprintf(buf, cap, "%s", msg);
    } else {
        std::snprintf(buf, cap, "error %d", ev);
    }
    return buf;
}

class aot_error_category final : public error_category {
  public:
    const char *name() const noexcept override {
        return "generic";
    }
    string message(int ev) const override {
        char buf[256];
        return string(aot_strerror_copy(ev, buf, sizeof(buf)));
    }
};

static const error_category &aot_generic_category() {
    static const aot_error_category cat;
    return cat;
}

const error_category &generic_category() noexcept {
    return aot_generic_category();
}

const error_category &system_category() noexcept {
    return aot_generic_category();
}

string error_code::message() const {
    return __cat_ ? __cat_->message(__val_) : string();
}

string error_condition::message() const {
    return __cat_ ? __cat_->message(__val_) : string();
}

// call_once / mutex / condition_variable
void __call_once(volatile once_flag::_State_type &state, void *arg, void (*func)(void *)) {
    once_flag::_State_type expected = once_flag::_Unset;
    if (__atomic_compare_exchange_n(&state, &expected, once_flag::_Pending, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        func(arg);
        __atomic_store_n(&state, once_flag::_Complete, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != once_flag::_Complete) {
        // spin briefly; call_once users in AOT are mostly shutdown/init paths
    }
}

void __throw_system_error(int ev, const char *what) {
    std::fprintf(stderr, "nari-aot: system error %d: %s\n", ev, what ? what : "");
    std::abort();
}

void mutex::lock() {
    int ec = __libcpp_mutex_lock(&__m_);
    if (ec) {
        __throw_system_error(ec, "mutex lock failed");
    }
}

bool mutex::try_lock() noexcept {
    return __libcpp_mutex_trylock(&__m_);
}

void mutex::unlock() noexcept {
    __libcpp_mutex_unlock(&__m_);
}

condition_variable::~condition_variable() {
    __libcpp_condvar_destroy(&__cv_);
}

void condition_variable::notify_one() noexcept {
    __libcpp_condvar_signal(&__cv_);
}

void condition_variable::notify_all() noexcept {
    __libcpp_condvar_broadcast(&__cv_);
}

void condition_variable::wait(unique_lock<mutex> &lk) noexcept {
    __libcpp_condvar_wait(&__cv_, lk.mutex()->native_handle());
}

void condition_variable::__do_timed_wait(unique_lock<mutex> &lk, chrono::time_point<chrono::system_clock, chrono::nanoseconds> tp) noexcept {
    if (!lk.owns_lock()) {
        __throw_system_error(EPERM, "condition_variable::timed wait: mutex not locked");
    }
    using namespace chrono;
    time_t sec = system_clock::to_time_t(system_clock::time_point(duration_cast<system_clock::duration>(tp.time_since_epoch())));
    long nsec = static_cast<long>(tp.time_since_epoch().count() % 1000000000LL);
    if (nsec < 0) {
        nsec += 1000000000L;
        --sec;
    }
    timespec ts{sec, nsec};
    __libcpp_condvar_timedwait(&__cv_, lk.mutex()->native_handle(), &ts);
}

// thread
__thread_struct::__thread_struct() : __p_(nullptr) {
}
__thread_struct::~__thread_struct() {
}

__thread_specific_ptr<__thread_struct> &__thread_local_data() {
    static __thread_specific_ptr<__thread_struct> data;
    return data;
}

thread::~thread() {
    if (joinable()) {
        std::terminate();
    }
}

void thread::join() {
    if (!joinable()) {
        __throw_system_error(EINVAL, "thread::join failed: not joinable");
    }
    int ec = __libcpp_thread_join(&__t_);
    __t_ = _LIBCPP_NULL_THREAD;
    if (ec) {
        __throw_system_error(ec, "thread::join failed");
    }
}

void thread::detach() {
    if (!joinable()) {
        __throw_system_error(EINVAL, "thread::detach failed: not joinable");
    }
    int ec = __libcpp_thread_detach(&__t_);
    __t_ = _LIBCPP_NULL_THREAD;
    if (ec) {
        __throw_system_error(ec, "thread::detach failed");
    }
}

unsigned thread::hardware_concurrency() noexcept {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<unsigned>(n) : 1u;
}

} // namespace __1
} // namespace std

namespace std {
void terminate() noexcept {
    std::abort();
}
} // namespace std

// C++ runtime ABI
static void *aot_alloc_or_abort(size_t n) {
    void *p = std::malloc(n ? n : 1);
    if (!p) {
        std::fprintf(stderr, "nari-aot: out of memory\n");
        std::abort();
    }
    return p;
}

void *operator new(size_t n) {
    return aot_alloc_or_abort(n);
}
void *operator new[](size_t n) {
    return aot_alloc_or_abort(n);
}
void *operator new(size_t n, const std::nothrow_t &) noexcept {
    return std::malloc(n ? n : 1);
}
void *operator new[](size_t n, const std::nothrow_t &) noexcept {
    return std::malloc(n ? n : 1);
}
void operator delete(void *p) noexcept {
    std::free(p);
}
void operator delete[](void *p) noexcept {
    std::free(p);
}
void operator delete(void *p, size_t) noexcept {
    std::free(p);
}
void operator delete[](void *p, size_t) noexcept {
    std::free(p);
}

namespace std {
static new_handler aot_new_handler = nullptr;
new_handler set_new_handler(new_handler h) noexcept {
    new_handler old = aot_new_handler;
    aot_new_handler = h;
    return old;
}
} // namespace std

extern "C" void __cxa_pure_virtual() {
    std::abort();
}

// Function-local static guard support
extern "C" int __cxa_guard_acquire(uint64_t *guard) {
    // bit 0: initialized; bit 63: construction in progress
    for (;;) {
        uint64_t v = __atomic_load_n(guard, __ATOMIC_ACQUIRE);
        if (v & 1) {
            return 0;
        }
        if (v == 0) {
            uint64_t expected = 0;
            if (__atomic_compare_exchange_n(guard, &expected, (1ULL << 63), false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return 1;
            }
        }
    }
}

extern "C" void __cxa_guard_release(uint64_t *guard) {
    __atomic_store_n(guard, 1ULL, __ATOMIC_RELEASE);
}

extern "C" void __cxa_guard_abort(uint64_t *guard) {
    __atomic_store_n(guard, 0ULL, __ATOMIC_RELEASE);
}

extern "C" int __cxa_thread_atexit_impl(void (*)(void *), void *, void *) noexcept;
extern "C" int __cxa_thread_atexit(void (*dtor)(void *), void *obj, void *dso) noexcept {
    return __cxa_thread_atexit_impl(dtor, obj, dso);
}
