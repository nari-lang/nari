// JSON builtins
#include "common.h"
#include "common_data.h"
#include "json_dom.h"

#include <charconv>
#if defined(NARI_AOT_NO_INTERPRETER) && defined(__clang__)
#define NARI_AOT_MINIMIZE __attribute__((minsize))
#else
#define NARI_AOT_MINIMIZE
#endif
#if defined(__SSE2__) || defined(__AVX2__)
#include <immintrin.h>
#endif

// thank you to simdjson for most of this simd accelerated code!!
// simd is black magic sometimes
//
// also refer to https://graphics.stanford.edu/~seander/bithacks.html#ZeroInWord for the bit twiddling fun

// 256-byte lookup table: 1 for control chars (< 0x20), '"', or '\\'.
static constexpr uint8_t JsonStrStop[256] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, // 0x00..0x1F
    0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, // 0x20..0x3F ('"' = 0x22)
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, // 0x40..0x5F ('\\' = 0x5C)
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

// returns pointer to first byte in [p, end) that is '< 0x20', '"', or '\\', or `end` if all bytes are clean unescaped JSON string bytes.
static NARI_ALWAYS_INLINE const char *json_scan_clean_simd(const char *p, const char *end) noexcept {
#ifdef __AVX2__
    if (end - p >= 32) {
        const __m256i v_ctrl = _mm256_set1_epi8(0x1F);
        const __m256i v_quote = _mm256_set1_epi8('"');
        const __m256i v_bs = _mm256_set1_epi8('\\');
        do {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p));
            const __m256i is_ctrl = _mm256_cmpeq_epi8(_mm256_min_epu8(v, v_ctrl), v);
            const __m256i is_q = _mm256_cmpeq_epi8(v, v_quote);
            const __m256i is_b = _mm256_cmpeq_epi8(v, v_bs);
            const uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_or_si256(is_ctrl, _mm256_or_si256(is_q, is_b))));
            if (mask != 0) {
                return p + nari_bits::ctz32(mask);
            }
            p += 32;
        } while (end - p >= 32);
    }
#endif
#ifdef __SSE2__
    if (end - p >= 16) {
        const __m128i v_ctrl = _mm_set1_epi8(0x1F);
        const __m128i v_zero = _mm_setzero_si128();
        const __m128i v_quote = _mm_set1_epi8('"');
        const __m128i v_bs = _mm_set1_epi8('\\');
        do {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
            const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), v_zero);
            const __m128i is_q = _mm_cmpeq_epi8(v, v_quote);
            const __m128i is_b = _mm_cmpeq_epi8(v, v_bs);
            const uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_or_si128(is_ctrl, _mm_or_si128(is_q, is_b))));
            if (mask != 0) {
                return p + nari_bits::ctz32(mask);
            }
            p += 16;
        } while (end - p >= 16);
    }
#endif
    // 8-byte SWAR scan for medium-short strings (8..15 bytes, e.g. "user-1234").
    while (end - p >= 8) {
        uint64_t w;
        std::memcpy(&w, p, 8);
        // Only valid for pure ASCII (no high bits set). Fall through on UTF-8 bytes >= 0x80.
        if (NARI_LIKELY((w & 0x8080808080808080ULL) == 0)) {
            const uint64_t lt20 = (w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL;
            const uint64_t xq = w ^ 0x2222222222222222ULL;
            const uint64_t has_q = (xq - 0x0101010101010101ULL) & ~xq & 0x8080808080808080ULL;
            const uint64_t xb = w ^ 0x5C5C5C5C5C5C5C5CULL;
            const uint64_t has_b = (xb - 0x0101010101010101ULL) & ~xb & 0x8080808080808080ULL;
            const uint64_t hit = lt20 | has_q | has_b;
            if (hit != 0) {
                return p + (nari_bits::ctz64(hit) >> 3);
            }
            p += 8;
            continue;
        }
        break;
    }
    while (p < end && !JsonStrStop[static_cast<unsigned char>(*p)]) {
        p++;
    }
    return p;
}

// Fast inline byte comparison for short JSON keys (avoids libc memcmp call).
static NARI_ALWAYS_INLINE bool json_eq_short(const char *a, const char *b, size_t n) noexcept {
    if (NARI_LIKELY(n <= 8)) {
        if (n >= 4) {
            uint32_t a0, b0, a1, b1;
            std::memcpy(&a0, a, 4);
            std::memcpy(&b0, b, 4);
            std::memcpy(&a1, a + n - 4, 4);
            std::memcpy(&b1, b + n - 4, 4);
            return ((a0 ^ b0) | (a1 ^ b1)) == 0;
        }
        for (size_t i = 0; i < n; ++i) {
            if (a[i] != b[i]) {
                return false;
            }
        }
        return true;
    }
    if (NARI_LIKELY(n <= 16)) {
        uint64_t a0, b0, a1, b1;
        std::memcpy(&a0, a, 8);
        std::memcpy(&b0, b, 8);
        std::memcpy(&a1, a + n - 8, 8);
        std::memcpy(&b1, b + n - 8, 8);
        return ((a0 ^ b0) | (a1 ^ b1)) == 0;
    }
    return std::memcmp(a, b, n) == 0;
}

// max container nesting for JSON serialization; also bounds C-stack recursion.
static constexpr size_t kJsonMaxDepth = 512;

// Fast stack-backed container cycle tracker for compact serialization.
// Uses a 128-byte inline buffer (depth <= 16) with cold heap overflow for deep nesting.
struct JsonSeenStack {
    static constexpr size_t kInlineCap = 16;
    const void *inline_buf[kInlineCap];
    const void **overflow = nullptr;
    size_t len = 0;

    ~JsonSeenStack() {
        if (NARI_UNLIKELY(overflow != nullptr)) {
            std::free(overflow);
        }
    }
    NARI_ALWAYS_INLINE bool enter(const void *p) noexcept {
        if (NARI_UNLIKELY(len >= kJsonMaxDepth)) {
            return false;
        }
        const void *const *arr = NARI_LIKELY(overflow == nullptr) ? inline_buf : overflow;
        if (NARI_UNLIKELY(len > 0)) {
            for (size_t i = 0; i < len; ++i) {
                if (NARI_UNLIKELY(arr[i] == p)) {
                    return false;
                }
            }
        }
        if (NARI_LIKELY(len < kInlineCap && overflow == nullptr)) {
            inline_buf[len++] = p;
            return true;
        }
        return enter_slow(p);
    }
    NARI_ATTR_NOINLINE NARI_ATTR_COLD bool enter_slow(const void *p) noexcept {
        if (!overflow) {
            overflow = static_cast<const void **>(std::malloc(kJsonMaxDepth * sizeof(void *)));
            if (!overflow) {
                return false;
            }
            std::memcpy(overflow, inline_buf, len * sizeof(void *));
        }
        overflow[len++] = p;
        return true;
    }
    NARI_ALWAYS_INLINE void leave() noexcept {
        --len;
    }
};

// JSON builtins

static bool json_enter(std::vector<const void *> &seen, const void *p) {
    if (seen.size() >= kJsonMaxDepth) {
        return false;
    }
    for (const void *q : seen) {
        if (q == p) {
            return false;
        }
    }
    seen.push_back(p);
    return true;
}

// Nari Value -> JsonValue DOM (used for indented stringify). On cyclic or
// too-deeply-nested input, sets ok=false and leaves `out` partial.
NARI_AOT_MINIMIZE static bool value_to_jdom(const Value &v, JsonValue &out, std::vector<const void *> &seen, bool &ok) {
    if (v.is_none()) {
        out = JsonValue();
        return true;
    }
    if (v.is_bool()) {
        out = JsonValue(v.get_bool());
        return true;
    }
    if (v.is_int()) {
        out = JsonValue(v.get_int());
        return true;
    }
    if (v.is_float()) {
        out = JsonValue(v.get_float());
        return true;
    }
    if (v.is_string()) {
        out = JsonValue(v.get_string());
        return true;
    }
    if (v.is_bytes()) {
        out = JsonValue::array();
        for (uint8_t byte : v.get_bytes()) {
            out.tp_array.push_back(JsonValue(static_cast<int64_t>(byte)));
        }
        return true;
    }
    if (v.is_array()) {
        if (!json_enter(seen, v.heap_ptr())) {
            ok = false;
            return false;
        }
        out = JsonValue::array();
        for (const auto &el : v.get_array()) {
            JsonValue child;
            if (!value_to_jdom(el, child, seen, ok)) {
                return false;
            }
            out.tp_array.push_back(std::move(child));
        }
        seen.pop_back();
        return true;
    }
    if (v.is_object()) {
        if (!json_enter(seen, v.heap_ptr())) {
            ok = false;
            return false;
        }
        out = JsonValue::object();
        const ObjectObj *oobj = v.get_obj_ptr();
        for (const auto &name : oobj->get_keys()) {
            if (const Value *val = oobj->get_field(name)) {
                JsonValue child;
                if (!value_to_jdom(*val, child, seen, ok)) {
                    return false;
                }
                out.tp_object[name] = std::move(child);
            }
        }
        seen.pop_back();
        return true;
    }
    // class instances: serialize fields like an object
    if (v.is_class_instance()) {
        if (!json_enter(seen, v.heap_ptr())) {
            ok = false;
            return false;
        }
        out = JsonValue::object();
        const ClassInstance *ci = v.get_class_instance();
        if (ci->layout) {
            for (size_t i = 0; i < ci->field_values.size(); i++) {
                JsonValue child;
                if (!value_to_jdom(ci->field_values[i], child, seen, ok)) {
                    return false;
                }
                out.tp_object[ci->layout->names[i]] = std::move(child);
            }
        }
        seen.pop_back();
        return true;
    }
    out = JsonValue();
    return true;
}

// Direct recursive-descent JSON -> Nari Value parser, no intermediate nlohmann DOM.
// Eliminates the lex->DOM-build->convert->DOM-destroy pipeline
namespace {
// parse errors are recorded in `ok`/`err` and unwound by normal returns
struct JsonDirectParser {
    const char *p;
    const char *end;
    bool ok = true;
    std::string err;
    // current container nesting, capped so malicious input can't overflow the C stack
    int depth = 0;
    // Shape cache across objects and calls within this ScriptRuntime.
    const ObjectShape **recent_shapes = nullptr;
    static constexpr size_t kRecentShapes = 8;

    void remember_shape(const ObjectShape *s) {
        if (!recent_shapes || !s || s->field_ids.empty()) {
            return;
        }
        if (recent_shapes[0] == s) {
            return;
        }
        size_t pos = kRecentShapes - 1;
        for (size_t i = 1; i < kRecentShapes; i++) {
            if (recent_shapes[i] == s) {
                pos = i;
                break;
            }
        }
        for (size_t i = pos; i > 0; i--) {
            recent_shapes[i] = recent_shapes[i - 1];
        }
        recent_shapes[0] = s;
    }

    static bool shape_keys_clean(const ObjectShape *s) {
        if (NARI_LIKELY(s->json_keys_clean != 0)) {
            return s->json_keys_clean == 1;
        }
        for (size_t i = 0; i < s->field_ids.size(); i++) {
            for (unsigned char c : s->name_at(i)) {
                if (c < 0x20 || c == '"' || c == '\\') {
                    s->json_keys_clean = 2;
                    return false;
                }
            }
        }
        s->json_keys_clean = 1;
        return true;
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD void fail(const char *msg) {
        if (ok) {
            ok = false;
            err = msg;
        }
    }

    NARI_ALWAYS_INLINE void skip_ws() {
        if (NARI_LIKELY(p >= end || static_cast<unsigned char>(*p) > ' ')) {
            return;
        }
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            p++;
        }
    }

    unsigned hex4() {
        unsigned v = 0;
        int rc = json_parse_hex4(p, end, v);
        if (rc == -1) {
            fail("invalid \\u escape");
            return 0;
        }
        if (rc == -2) {
            fail("invalid hex digit in \\u escape");
            return 0;
        }
        return v;
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD std::string parse_string() {
        // assumes *p == '"'
        p++;
        std::string out;
        while (ok) {
            const char *run = p;
            while (p < end && *p != '"' && *p != '\\' && static_cast<unsigned char>(*p) >= 0x20) {
                p++;
            }
            if (p > run) {
                out.append(run, static_cast<size_t>(p - run));
            }
            if (p >= end) {
                fail("unterminated string");
                break;
            }
            if (static_cast<unsigned char>(*p) < 0x20) {
                fail("unescaped control character in string");
                break;
            }
            char c = *p++;
            if (c == '"') {
                break;
            }
            if (c == '\\') {
                if (p >= end) {
                    fail("unterminated escape");
                    break;
                }
                char e = *p++;
                if (char decoded = json_decode_simple_escape(e)) {
                    out += decoded;
                } else if (e == 'u') {
                    unsigned cp = hex4();
                    if (!ok) {
                        break;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        // high surrogate: expect a following \uXXXX low surrogate
                        if (p + 1 < end && p[0] == '\\' && p[1] == 'u') {
                            p += 2;
                            unsigned lo = hex4();
                            if (!ok) {
                                break;
                            }
                            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                json_append_utf8(out, cp);
                                cp = lo;
                            }
                        }
                    }
                    json_append_utf8(out, cp);
                } else {
                    fail("invalid escape character");
                    break;
                }
            } else {
                out += c;
            }
        }
        return out;
    }

    NARI_ALWAYS_INLINE bool match_shape_key_clean(const std::string &expected) {
        const size_t size = expected.size();
        if (NARI_UNLIKELY(static_cast<size_t>(end - p) < size + 2 || *p != '"' || p[size + 1] != '"' || std::memcmp(p + 1, expected.data(), size) != 0)) {
            return false;
        }
        p += size + 2;
        return true;
    }

    NARI_ALWAYS_INLINE Value parse_string_value() {
        // Fast SIMD path: unescaped string directly to StringObj without temporary std::string.
        const char *run = p + 1;
        const char *q = json_scan_clean_simd(run, end);
        if (NARI_LIKELY(q < end && *q == '"')) {
            p = q + 1;
            return Value::make_string_sv(run, static_cast<size_t>(q - run));
        }
        return Value::make_string(parse_string());
    }

    NARI_ALWAYS_INLINE Value parse_number() {
        // Ultra-fast path for non-negative integers up to 14 digits (common in JSON payloads).
        if (NARI_LIKELY(p < end)) {
            unsigned d0 = static_cast<unsigned>(static_cast<unsigned char>(*p) - '0');
            if (NARI_LIKELY(d0 >= 1 && d0 <= 9)) {
                const char *q = p + 1;
                uint64_t val = d0;
                while (q < end) {
                    unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*q) - '0');
                    if (d > 9) {
                        break;
                    }
                    val = val * 10 + d;
                    q++;
                }
                const size_t ndig = static_cast<size_t>(q - p);
                if (NARI_LIKELY(ndig <= 14 && (q >= end || (*q != '.' && *q != 'e' && *q != 'E')))) {
                    p = q;
                    return Value::make_int(static_cast<int64_t>(val));
                }
            } else if (d0 == 0) {
                const char *q = p + 1;
                if (NARI_LIKELY(q >= end || (*q != '.' && *q != 'e' && *q != 'E' && static_cast<unsigned>(static_cast<unsigned char>(*q) - '0') > 9))) {
                    p = q;
                    return Value::make_int(0);
                }
            }
        }
        return parse_number_slow();
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD Value parse_number_slow() {
        const char *start = p;
        bool negative = false;
        if (p < end && *p == '-') {
            negative = true;
            p++;
        }
        if (p >= end || *p < '0' || *p > '9') {
            fail("invalid number");
            return Value::none();
        }
        bool is_float = false;
        bool int_overflow = false;
        uint64_t magnitude = 0;
        const uint64_t max_magnitude = negative ? uint64_t(INT64_MAX) + 1 : uint64_t(INT64_MAX);
        if (*p == '0') {
            p++;
            if (p < end && *p >= '0' && *p <= '9') {
                fail("leading zero in number");
                return Value::none();
            }
        } else {
            const char *dstart = p;
            while (p < end && *p >= '0' && *p <= '9') {
                const uint64_t digit = static_cast<uint64_t>(*p - '0');
                if (NARI_LIKELY(static_cast<size_t>(p - dstart) < 18)) {
                    magnitude = magnitude * 10 + digit;
                } else if (!int_overflow) {
                    if (magnitude > (max_magnitude - digit) / 10) {
                        int_overflow = true;
                    } else {
                        magnitude = magnitude * 10 + digit;
                    }
                }
                p++;
            }
        }
        if (p < end && *p == '.') {
            is_float = true;
            p++;
            if (p >= end || *p < '0' || *p > '9') {
                fail("invalid fractional part in number");
                return Value::none();
            }
            while (p < end && *p >= '0' && *p <= '9') {
                p++;
            }
        }
        if (p < end && (*p == 'e' || *p == 'E')) {
            is_float = true;
            p++;
            if (p < end && (*p == '+' || *p == '-')) {
                p++;
            }
            if (p >= end || *p < '0' || *p > '9') {
                fail("invalid exponent in number");
                return Value::none();
            }
            while (p < end && *p >= '0' && *p <= '9') {
                p++;
            }
        }
        // Fast path: a plain integer (no '.'/'e'/'E').
        if (!is_float && !int_overflow) {
            if (negative) {
                if (magnitude == uint64_t(INT64_MAX) + 1) {
                    return Value::make_int_checked(INT64_MIN);
                }
                return Value::make_int_checked(-static_cast<int64_t>(magnitude));
            }
            return Value::make_int_checked(static_cast<int64_t>(magnitude));
        }
        std::string num(start, static_cast<size_t>(p - start));
        char *endp = nullptr;
        double dv = std::strtod(num.c_str(), &endp);
        if (!endp || endp != num.c_str() + num.size() || std::isnan(dv)) {
            fail("invalid number");
            return Value::none();
        }
        return Value::make_float(dv);
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD Value parse_array_slow(const uint64_t *iv_raw, size_t count) {
        std::vector<Value> overflow;
        overflow.reserve(count + 16);
        for (size_t i = 0; i < count; i++) {
            overflow.push_back(Value::from_raw(iv_raw[i]));
        }
        while (ok) {
            Value v = parse_value();
            if (!ok) {
                break;
            }
            overflow.push_back(std::move(v));
            skip_ws();
            if (p >= end) {
                fail("unterminated array");
                break;
            }
            char c = *p++;
            if (c == ']') {
                break;
            }
            if (c != ',') {
                fail("expected ',' or ']' in array");
                break;
            }
        }
        return Value::make_array(std::move(overflow));
    }

    Value parse_array() {
        p++; // '['
        skip_ws();
        if (p < end && *p == ']') {
            p++;
            return Value::make_array(nullptr, 0);
        }
        constexpr size_t kInlineArr = 16;
        uint64_t iv_raw[kInlineArr];
        size_t count = 0;

        // Fast path for compact non-negative integer arrays (e.g. [4,2,2]).
        // Falls back cleanly to the general loop on whitespace, floats, negatives,
        // leading zeros, non-int elements, >14 digits, or >kInlineArr elements.
        while (p < end && count < kInlineArr) {
            unsigned d0 = static_cast<unsigned>(static_cast<unsigned char>(*p) - '0');
            if (d0 > 9) {
                break;
            }
            const char *q = p + 1;
            uint64_t val = d0;
            if (d0 != 0) {
                while (q < end) {
                    unsigned d = static_cast<unsigned>(static_cast<unsigned char>(*q) - '0');
                    if (d > 9) {
                        break;
                    }
                    val = val * 10 + d;
                    q++;
                }
            }
            if (NARI_UNLIKELY(q >= end || static_cast<size_t>(q - p) > 14)) {
                break;
            }
            const char term = *q;
            if (term == ',') {
                iv_raw[count++] = Value::make_int(static_cast<int64_t>(val)).raw_bits();
                p = q + 1;
                continue;
            }
            if (term == ']') {
                iv_raw[count++] = Value::make_int(static_cast<int64_t>(val)).raw_bits();
                p = q + 1;
                goto alloc_array;
            }
            break;
        }

        while (ok) {
            if (NARI_UNLIKELY(count == kInlineArr)) {
                return parse_array_slow(iv_raw, count);
            }
            Value v = parse_value_fast();
            if (NARI_UNLIKELY(!ok)) {
                break;
            }
            iv_raw[count++] = v.raw_bits();
            skip_ws();
            if (NARI_UNLIKELY(p >= end)) {
                fail("unterminated array");
                break;
            }
            char c = *p++;
            if (c == ']') {
                break;
            }
            if (NARI_UNLIKELY(c != ',')) {
                fail("expected ',' or ']' in array");
                break;
            }
        }
        if (NARI_UNLIKELY(!ok)) {
            return Value::make_array(nullptr, 0);
        }
    alloc_array:
        auto &gc = GarbageCollector::instance();
        ArrayObj *arr = gc.pop_recycled_array();
        if (NARI_UNLIKELY(!arr)) {
            arr = new ArrayObj();
            arr->type_tag = ValueTag::Array;
        }
        if (count > 0) {
            if (NARI_UNLIKELY(arr->v.capacity() < count)) {
                arr->v.reserve(count);
            }
            Value *dst = arr->v.storage_begin;
            for (size_t i = 0; i < count; ++i) {
                dst[i] = Value::from_raw(iv_raw[i]);
            }
            arr->v.storage_end = dst + count;
        }
        gc.track_new_fast(arr, static_cast<uint32_t>(sizeof(ArrayObj)));
        return Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(arr));
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD Value parse_object_slow(const ObjectShape *expected_shape, const uint64_t *iv_raw, size_t count, bool already_closed) {
        Value obj = Value::make_object();
        ObjectObj *oobj = obj.get_obj_ptr();
        if (expected_shape) {
            for (size_t i = 0; i < count; i++) {
                oobj->set_field(expected_shape->name_at(i), Value::from_raw(iv_raw[i]));
            }
        }
        if (already_closed) {
            if (!oobj->dict_mode && !oobj->shape->field_ids.empty()) {
                remember_shape(oobj->shape);
            }
            return obj;
        }
        while (ok) {
            skip_ws();
            if (p >= end || *p != '"') {
                fail("expected string key in object");
                break;
            }
            std::string key = parse_string();
            if (!ok) {
                break;
            }
            skip_ws();
            if (p >= end || *p++ != ':') {
                fail("expected ':' in object");
                break;
            }
            Value v = parse_value();
            if (!ok) {
                break;
            }
            oobj->set_field(key, std::move(v));
            skip_ws();
            if (p >= end) {
                fail("unterminated object");
                break;
            }
            char c = *p++;
            if (c == '}') {
                break;
            }
            if (c != ',') {
                fail("expected ',' or '}' in object");
                break;
            }
        }
        if (!ok) {
            return Value::make_object();
        }
        if (!oobj->dict_mode && !oobj->shape->field_ids.empty()) {
            remember_shape(oobj->shape);
        }
        return obj;
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD Value parse_object_unsliced(const ObjectShape *expected_shape, size_t matched_si, bool shape_has_slices) {
        uint64_t iv_raw[ObjectObj::kInlineFieldCap];
        const size_t expected_count = expected_shape->field_ids.size();
        const char *arena = shape_has_slices ? expected_shape->json_key_arena.data() : nullptr;
        const ObjectShape::JsonKeySlice *slices = shape_has_slices ? expected_shape->json_key_slices.data() : nullptr;
        size_t count = 0;
        while (ok) {
            skip_ws();
            if (NARI_UNLIKELY(p >= end || *p != '"')) {
                fail("expected string key in object");
                return Value::make_object();
            }
            if (NARI_UNLIKELY(count >= expected_count)) {
                return parse_object_slow(expected_shape, iv_raw, count, false);
            }
            bool matched_colon = false;
            if (slices != nullptr) {
                const auto &sl = slices[count];
                const char *kdata = arena + sl.off + (count ? 1 : 0);
                const size_t klen = sl.len - (count ? 1 : 0);
                if (NARI_LIKELY(static_cast<size_t>(end - p) >= klen && json_eq_short(p, kdata, klen))) {
                    p += klen;
                    matched_colon = true;
                } else if (static_cast<size_t>(end - p) >= klen - 1 && json_eq_short(p, kdata, klen - 1)) {
                    p += klen - 1;
                } else {
                    return parse_object_slow(expected_shape, iv_raw, count, false);
                }
            } else if (!match_shape_key_clean(expected_shape->name_at(count))) {
                return parse_object_slow(expected_shape, iv_raw, count, false);
            }
            if (NARI_UNLIKELY(!matched_colon)) {
                skip_ws();
                if (p >= end || *p++ != ':') {
                    fail("expected ':' in object");
                    return Value::make_object();
                }
            }
            Value v = parse_value_fast();
            if (NARI_UNLIKELY(!ok)) {
                return Value::make_object();
            }
            iv_raw[count++] = v.raw_bits();
            skip_ws();
            if (NARI_UNLIKELY(p >= end)) {
                fail("unterminated object");
                return Value::make_object();
            }
            char c = *p++;
            if (c == '}') {
                break;
            }
            if (NARI_UNLIKELY(c != ',')) {
                fail("expected ',' or '}' in object");
                return Value::make_object();
            }
        }
        if (NARI_UNLIKELY(count != expected_count)) {
            return parse_object_slow(expected_shape, iv_raw, count, true);
        }
        ObjectObj *oobj = static_cast<ObjectObj *>(ObjectObj::pool.try_pop_fast());
        Value *dst;
        if (NARI_LIKELY(oobj != nullptr && oobj->gc_fast_obj == 1)) {
            oobj->shape = expected_shape;
            dst = oobj->inline_fields_ptr();
            oobj->fields.storage_end = dst + count;
            if (NARI_UNLIKELY(oobj->shape_version != count)) {
                oobj->shape_version = static_cast<uint32_t>(count);
            }
        } else if (oobj != nullptr) {
            new (oobj) ObjectObj(expected_shape, static_cast<uint32_t>(count));
            dst = oobj->inline_fields_ptr();
        } else {
            oobj = new ObjectObj(expected_shape, static_cast<uint32_t>(count));
            dst = oobj->inline_fields_ptr();
        }
        for (size_t i = 0; i < count; ++i) {
            dst[i] = Value::from_raw(iv_raw[i]);
        }
        GarbageCollector::instance().track_new_fast(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + count * sizeof(Value)));
        if (NARI_UNLIKELY(matched_si != 0)) {
            remember_shape(expected_shape);
        }
        return Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj));
    }

    Value parse_object() {
        p++; // '{'
        skip_ws();
        if (p < end && *p == '}') {
            p++;
            return Value::make_object();
        }

        // match a recently-seen shape with <= kInlineFieldCap fields in order
        const ObjectShape *expected_shape = nullptr;
        size_t matched_si = 0;
        bool shape_has_slices = false;
        bool field0_matched = false;
        if (NARI_LIKELY(recent_shapes && p < end && *p == '"')) {
            for (size_t si = 0; si < kRecentShapes; si++) {
                const ObjectShape *cand = recent_shapes[si];
                if (!cand) {
                    break;
                }
                const size_t nf = cand->field_ids.size();
                if (nf == 0 || nf > ObjectObj::kInlineFieldCap) {
                    continue;
                }
                if (NARI_LIKELY(cand->json_key_slices.size() == nf)) {
                    const auto &sl0 = cand->json_key_slices[0]; // "\"key\":"
                    const char *k0 = cand->json_key_arena.data() + sl0.off;
                    if (NARI_LIKELY(static_cast<size_t>(end - p) >= sl0.len && json_eq_short(p, k0, sl0.len))) {
                        expected_shape = cand;
                        matched_si = si;
                        shape_has_slices = true;
                        field0_matched = true;
                        p += sl0.len;
                        break;
                    }
                    if (static_cast<size_t>(end - p) >= sl0.len - 1 && json_eq_short(p, k0, sl0.len - 1)) {
                        expected_shape = cand;
                        matched_si = si;
                        shape_has_slices = true;
                        break;
                    }
                } else if (shape_keys_clean(cand)) {
                    const std::string &k0 = cand->name_at(0);
                    const size_t sz = k0.size();
                    if (static_cast<size_t>(end - p) >= sz + 2 && p[sz + 1] == '"' && json_eq_short(p + 1, k0.data(), sz)) {
                        expected_shape = cand;
                        matched_si = si;
                        break;
                    }
                }
            }
        }

        if (NARI_UNLIKELY(!expected_shape)) {
            return parse_object_slow(nullptr, nullptr, 0, false);
        }

        if (NARI_UNLIKELY(!field0_matched)) {
            return parse_object_unsliced(expected_shape, matched_si, shape_has_slices);
        }

        uint64_t iv_raw[ObjectObj::kInlineFieldCap];
        const size_t expected_count = expected_shape->field_ids.size();
        const char *arena = expected_shape->json_key_arena.data();
        const ObjectShape::JsonKeySlice *slices = expected_shape->json_key_slices.data();
        size_t count = 0;

        // super super fast compact JSON loop.
        // Matches ",\"key\":" in a single word/16B compare!!
        for (;;) {
            Value v = parse_value_fast();
            if (NARI_UNLIKELY(!ok)) {
                return Value::make_object();
            }
            iv_raw[count++] = v.raw_bits();
            if (NARI_LIKELY(count < expected_count)) {
                const auto &sl = slices[count]; // ",\"key\":"
                if (NARI_LIKELY(static_cast<size_t>(end - p) >= sl.len && json_eq_short(p, arena + sl.off, sl.len))) {
                    p += sl.len;
                    continue;
                }
            } else if (NARI_LIKELY(p < end && *p == '}')) {
                p++;
                break;
            }
            if (NARI_LIKELY(p < end && *p == '}')) {
                p++;
                break;
            }
            // Whitespace or key mismatch! Fall back to slow path.
            skip_ws();
            if (NARI_UNLIKELY(p >= end)) {
                fail("unterminated object");
                return Value::make_object();
            }
            char c = *p++;
            if (c == '}') {
                break;
            }
            if (NARI_UNLIKELY(c != ',')) {
                fail("expected ',' or '}' in object");
                return Value::make_object();
            }
            if (NARI_UNLIKELY(count >= expected_count)) {
                return parse_object_slow(expected_shape, iv_raw, count, false);
            }
            skip_ws();
            const auto &sl = slices[count];
            const char *kdata = arena + sl.off + 1; // "\"key\":"
            const size_t klen = sl.len - 1;
            if (static_cast<size_t>(end - p) >= klen && json_eq_short(p, kdata, klen)) {
                p += klen;
            } else if (static_cast<size_t>(end - p) >= klen - 1 && json_eq_short(p, kdata, klen - 1)) {
                p += klen - 1;
                skip_ws();
                if (p >= end || *p++ != ':') {
                    fail("expected ':' in object");
                    return Value::make_object();
                }
            } else {
                return parse_object_slow(expected_shape, iv_raw, count, false);
            }
        }
        if (NARI_UNLIKELY(count != expected_count)) {
            return parse_object_slow(expected_shape, iv_raw, count, true);
        }

        // Fast path. All keys matched `expected_shape` in order (count <= kInlineFieldCap).
        ObjectObj *oobj = static_cast<ObjectObj *>(ObjectObj::pool.try_pop_fast());
        Value *dst;
        if (NARI_LIKELY(oobj != nullptr && oobj->gc_fast_obj == 1)) {
            oobj->shape = expected_shape;
            dst = oobj->inline_fields_ptr();
            oobj->fields.storage_end = dst + count;
            if (NARI_UNLIKELY(oobj->shape_version != count)) {
                oobj->shape_version = static_cast<uint32_t>(count);
            }
        } else if (oobj != nullptr) {
            new (oobj) ObjectObj(expected_shape, static_cast<uint32_t>(count));
            dst = oobj->inline_fields_ptr();
        } else {
            oobj = new ObjectObj(expected_shape, static_cast<uint32_t>(count));
            dst = oobj->inline_fields_ptr();
        }
        for (size_t i = 0; i < count; ++i) {
            dst[i] = Value::from_raw(iv_raw[i]);
        }
        GarbageCollector::instance().track_new_fast(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + count * sizeof(Value)));
        if (NARI_UNLIKELY(matched_si != 0)) {
            remember_shape(expected_shape);
        }
        return Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj));
    }

    bool match_lit(const char *lit) {
        size_t n = std::strlen(lit);
        if (static_cast<size_t>(end - p) < n || std::memcmp(p, lit, n) != 0) {
            return false;
        }
        p += n;
        return true;
    }

    NARI_ALWAYS_INLINE Value parse_value_fast() {
        if (NARI_UNLIKELY(!ok)) {
            return Value::none();
        }
        skip_ws();
        if (NARI_UNLIKELY(p >= end)) {
            fail("unexpected end of JSON input");
            return Value::none();
        }
        char c = *p;
        if (static_cast<unsigned>(static_cast<unsigned char>(c) - '0') <= 9) {
            return parse_number();
        }
        if (c == '"') {
            return parse_string_value();
        }
        if (c == 't') {
            if (NARI_UNLIKELY(end - p < 4 || std::memcmp(p, "true", 4) != 0)) {
                fail("invalid literal");
                return Value::none();
            }
            p += 4;
            return Value::make_bool(true);
        }
        if (c == 'f') {
            if (NARI_UNLIKELY(end - p < 5 || std::memcmp(p, "false", 5) != 0)) {
                fail("invalid literal");
                return Value::none();
            }
            p += 5;
            return Value::make_bool(false);
        }
        if (c == 'n') {
            if (NARI_UNLIKELY(end - p < 4 || std::memcmp(p, "null", 4) != 0)) {
                fail("invalid literal");
                return Value::none();
            }
            p += 4;
            return Value::none();
        }
        if (c == '[') {
            if (NARI_UNLIKELY(depth >= static_cast<int>(kJsonMaxDepth))) {
                fail("nesting too deep");
                return Value::none();
            }
            depth++;
            Value v = parse_array();
            depth--;
            return v;
        }
        return parse_value();
    }

    Value parse_value() {
        if (!ok) {
            return Value::none();
        }
        skip_ws();
        if (p >= end) {
            fail("unexpected end of JSON input");
            return Value::none();
        }
        char c = *p;
        switch (c) {
            case '{': {
                if (depth >= static_cast<int>(kJsonMaxDepth)) {
                    fail("nesting too deep");
                    return Value::none();
                }
                depth++;
                Value v = parse_object();
                depth--;
                return v;
            }
            case '[': {
                if (depth >= static_cast<int>(kJsonMaxDepth)) {
                    fail("nesting too deep");
                    return Value::none();
                }
                depth++;
                Value v = parse_array();
                depth--;
                return v;
            }
            case '"':
                return parse_string_value();
            case 't':
                if (NARI_UNLIKELY(end - p < 4 || std::memcmp(p, "true", 4) != 0)) {
                    fail("invalid literal");
                    return Value::none();
                }
                p += 4;
                return Value::make_bool(true);
            case 'f':
                if (NARI_UNLIKELY(end - p < 5 || std::memcmp(p, "false", 5) != 0)) {
                    fail("invalid literal");
                    return Value::none();
                }
                p += 5;
                return Value::make_bool(false);
            case 'n':
                if (NARI_UNLIKELY(end - p < 4 || std::memcmp(p, "null", 4) != 0)) {
                    fail("invalid literal");
                    return Value::none();
                }
                p += 4;
                return Value::none();
            default:
                return parse_number();
        }
    }
};
} // namespace

// __json_parse(jsonString) -> Result<value, Error>
Value ScriptRuntime::builtin_json_parse(Value *argvals, size_t argc, const CallExpr *call) {
    if (argc < 1 || !argvals[0].is_string()) {
        return runtime_fatal("TypeError: JSON.parse requires a string argument", call);
    }
    const std::string &src = argvals[0].get_string();
    // No cross-parse shape cache, a thread_local ObjectShape* would dangle
    // if the shape registry were reset between runs on this thread.
    JsonDirectParser jp{src.data(), src.data() + src.size()};
    jp.recent_shapes = json_shape_cache;
    Value result = jp.parse_value();
    if (jp.ok) {
        jp.skip_ws();
        if (jp.p != jp.end) {
            jp.fail("unexpected trailing characters");
        }
    }
    if (!jp.ok) {
        return make_error_result("ParseError", "SyntaxError: JSON.parse failed: " + jp.err);
    }
    return make_ok(result);
}

bool ScriptRuntime::json_parse_direct(const Value &src_val, Value &out_val) {
    if (NARI_UNLIKELY(!src_val.is_string())) {
        return false;
    }
    const auto *so = static_cast<const StringObj *>(src_val.heap_ptr());
    const char *sdata = so->cached_data;
    const size_t slen = so->cached_len;
    JsonDirectParser jp{sdata, sdata + slen};
    jp.recent_shapes = json_shape_cache;
    Value result;
    if (NARI_LIKELY(slen > 0 && *sdata == '{')) {
        jp.depth = 1;
        result = jp.parse_object();
    } else {
        result = jp.parse_value();
    }
    if (NARI_LIKELY(jp.ok)) {
        jp.skip_ws();
        if (NARI_LIKELY(jp.p == jp.end)) {
            out_val = result;
            return true;
        }
    }
    return false;
}

// append JSON-escaped string contents (no surrounding quotes) to `out`, matching nlohmann's compact dump()
static void json_escape_into(const std::string &s, std::string &out) {
    // most strings (field names, "user-123", etc.) contain nothing that needs escaping.
    size_t clean = 0;
    while (clean < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[clean]);
        if (c < 0x20 || c == '"' || c == '\\') {
            break;
        }
        clean++;
    }
    if (clean == s.size()) {
        out.append(s);
        return;
    }
    out.append(s, 0, clean);
    json_escape_chars(
        s.data(),
        clean,
        s.size(),
        [&](char e) {
            out += '\\';
            out += e;
        },
        [&](char hi, char lo) {
            out += "\\u00";
            out += hi;
            out += lo;
        },
        [&](char raw) { out += raw; }
    );
}

// Fast flat char buffer for compact JSON serialization
struct JsonOutBuf {
    static constexpr size_t kStackCap = 512;
    char stack_buf[kStackCap];
    char *beg = stack_buf;
    char *cur = stack_buf;
    char *end = stack_buf + kStackCap;
    bool on_heap = false;

    ~JsonOutBuf() {
        if (on_heap) {
            std::free(beg);
        }
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD void grow(size_t need) {
        const size_t used = static_cast<size_t>(cur - beg);
        size_t new_cap = static_cast<size_t>(end - beg) * 2;
        if (new_cap < used + need) {
            new_cap = used + need + 64;
        }
        char *nb;
        if (on_heap) {
            nb = static_cast<char *>(std::realloc(beg, new_cap));
        } else {
            nb = static_cast<char *>(std::malloc(new_cap));
            if (nb) {
                std::memcpy(nb, beg, used);
            }
        }
        if (!nb) {
            std::abort();
        }
        beg = nb;
        cur = nb + used;
        end = nb + new_cap;
        on_heap = true;
    }

    NARI_ALWAYS_INLINE void ensure(size_t n) {
        if (NARI_UNLIKELY(static_cast<size_t>(end - cur) < n)) {
            grow(n);
        }
    }

    NARI_ALWAYS_INLINE void put(char c) {
        ensure(1);
        *cur++ = c;
    }

    NARI_ALWAYS_INLINE void put_bytes(const char *s, size_t n) {
        ensure(n);
        if (NARI_LIKELY(n <= 16)) {
            if (n >= 8) {
                uint64_t a, b;
                std::memcpy(&a, s, 8);
                std::memcpy(&b, s + n - 8, 8);
                std::memcpy(cur, &a, 8);
                std::memcpy(cur + n - 8, &b, 8);
            } else if (n >= 4) {
                uint32_t a, b;
                std::memcpy(&a, s, 4);
                std::memcpy(&b, s + n - 4, 4);
                std::memcpy(cur, &a, 4);
                std::memcpy(cur + n - 4, &b, 4);
            } else {
                for (size_t i = 0; i < n; ++i) {
                    cur[i] = s[i];
                }
            }
            cur += n;
            return;
        }
        std::memcpy(cur, s, n);
        cur += n;
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD void put_int_slow(int64_t v) {
        ensure(24);
        cur = nari_small_num::format_i64(cur, v);
    }

    NARI_ALWAYS_INLINE void put_int(int64_t v) {
        if (NARI_LIKELY(static_cast<uint64_t>(v) < 100000000ULL)) {
            ensure(8);
            uint32_t u = static_cast<uint32_t>(v);
            auto emit_4 = [&](uint32_t x, char *dst) {
                uint32_t q = x / 100;
                uint32_t r = x - q * 100;
                std::memcpy(dst, digits_lut + q * 2, 2);
                std::memcpy(dst + 2, digits_lut + r * 2, 2);
            };
            if (u < 10) {
                *cur++ = static_cast<char>('0' + u);
            } else if (u < 100) {
                std::memcpy(cur, digits_lut + u * 2, 2);
                cur += 2;
            } else if (u < 1000) {
                uint32_t q = u / 100;
                uint32_t r = u - q * 100;
                *cur++ = static_cast<char>('0' + q);
                std::memcpy(cur, digits_lut + r * 2, 2);
                cur += 2;
            } else if (u < 10000) {
                emit_4(u, cur);
                cur += 4;
            } else if (static_cast<uint64_t>(v) < 100000000ULL) {
                uint32_t hi = u / 10000;
                uint32_t lo = u - hi * 10000;
                if (hi < 10) {
                    *cur++ = static_cast<char>('0' + hi);
                } else if (hi < 100) {
                    std::memcpy(cur, digits_lut + hi * 2, 2);
                    cur += 2;
                } else if (hi < 1000) {
                    uint32_t q = hi / 100;
                    uint32_t r = hi - q * 100;
                    *cur++ = static_cast<char>('0' + q);
                    std::memcpy(cur, digits_lut + r * 2, 2);
                    cur += 2;
                } else {
                    emit_4(hi, cur);
                    cur += 4;
                }
                emit_4(lo, cur);
                cur += 4;
                return;
            } else {
                put_int_slow(v);
                return;
            }
            return;
        }
        put_int_slow(v);
    }

    NARI_ATTR_NOINLINE NARI_ATTR_COLD void put_escaped_string_slow(const char *data, size_t sz, size_t clean) {
        ensure(clean + 2);
        *cur++ = '"';
        std::memcpy(cur, data, clean);
        cur += clean;
        json_escape_chars(
            data,
            clean,
            sz,
            [&](char e) {
                ensure(2);
                cur[0] = '\\';
                cur[1] = e;
                cur += 2;
            },
            [&](char hi, char lo) {
                ensure(6);
                cur[0] = '\\';
                cur[1] = 'u';
                cur[2] = '0';
                cur[3] = '0';
                cur[4] = hi;
                cur[5] = lo;
                cur += 6;
            },
            [&](char raw) {
                ensure(1);
                *cur++ = raw;
            }
        );
        put('"');
    }

    NARI_ALWAYS_INLINE void put_escaped_string_sv(const char *data, size_t sz) {
        const char *stop = json_scan_clean_simd(data, data + sz);
        if (NARI_LIKELY(stop == data + sz)) {
            ensure(sz + 2);
            *cur++ = '"';
            if (NARI_LIKELY(sz <= 16)) {
                if (sz >= 8) {
                    uint64_t a, b;
                    std::memcpy(&a, data, 8);
                    std::memcpy(&b, data + sz - 8, 8);
                    std::memcpy(cur, &a, 8);
                    std::memcpy(cur + sz - 8, &b, 8);
                } else if (sz >= 4) {
                    uint32_t a, b;
                    std::memcpy(&a, data, 4);
                    std::memcpy(&b, data + sz - 4, 4);
                    std::memcpy(cur, &a, 4);
                    std::memcpy(cur + sz - 4, &b, 4);
                } else {
                    for (size_t i = 0; i < sz; ++i) {
                        cur[i] = data[i];
                    }
                }
            } else {
                std::memcpy(cur, data, sz);
            }
            cur += sz;
            *cur++ = '"';
            return;
        }
        put_escaped_string_slow(data, sz, static_cast<size_t>(stop - data));
    }

    NARI_ALWAYS_INLINE void put_escaped_string_quoted(const std::string &s) {
        put_escaped_string_sv(s.data(), s.size());
    }

    const char *data() const {
        return beg;
    }
    size_t size() const {
        return static_cast<size_t>(cur - beg);
    }
};

// Direct Value -> compact JSON text. Object/class keys are emitted in insertion order.
// Returns false on cyclic or too-deeply-nested input (out is left partial).
static bool value_to_json_buf(const Value &v, JsonOutBuf &out, JsonSeenStack &seen);

NARI_ATTR_NOINLINE NARI_ATTR_COLD static void json_put_float_slow(double d, JsonOutBuf &out) {
    std::string ftmp;
    append_json_float(ftmp, d);
    out.put_bytes(ftmp.data(), ftmp.size());
}

NARI_ATTR_NOINLINE NARI_ATTR_COLD static void json_init_shape_keys(const ObjectShape *sh) {
    const size_t n_named = sh->field_ids.size();
    sh->json_key_arena.clear();
    sh->json_key_slices.resize(n_named);
    for (size_t i = 0; i < n_named; i++) {
        const uint32_t off = static_cast<uint32_t>(sh->json_key_arena.size());
        if (i) {
            sh->json_key_arena.push_back(',');
        }
        sh->json_key_arena.push_back('"');
        json_escape_into(sh->name_at(i), sh->json_key_arena);
        sh->json_key_arena.append("\":", 2);
        sh->json_key_slices[i] = {off, static_cast<uint32_t>(sh->json_key_arena.size()) - off};
    }
}

NARI_ATTR_NOINLINE NARI_ATTR_COLD NARI_AOT_MINIMIZE static bool json_serialize_dict_object(const ObjectObj *o, JsonOutBuf &out, JsonSeenStack &seen) {
    bool first = true;
    for (const auto &name : o->get_keys()) {
        if (const Value *val = o->get_field(name)) {
            if (!first) {
                out.put(',');
            }
            first = false;
            out.put_escaped_string_quoted(name);
            out.put(':');
            if (!value_to_json_buf(*val, out, seen)) {
                return false;
            }
        }
    }
    return true;
}

NARI_ATTR_NOINLINE NARI_ATTR_COLD NARI_AOT_MINIMIZE static bool json_serialize_class_instance(const ClassInstance *ci, JsonOutBuf &out, JsonSeenStack &seen) {
    if (!seen.enter(ci)) {
        return false;
    }
    out.put('{');
    if (ci->layout) {
        for (size_t i = 0; i < ci->field_values.size(); i++) {
            if (i) {
                out.put(',');
            }
            out.put_escaped_string_quoted(ci->layout->names[i]);
            out.put(':');
            if (!value_to_json_buf(ci->field_values[i], out, seen)) {
                return false;
            }
        }
    }
    out.put('}');
    seen.leave();
    return true;
}

NARI_ATTR_NOINLINE NARI_ATTR_COLD NARI_AOT_MINIMIZE static void json_serialize_bytes(const BytesObj *bo, JsonOutBuf &out) {
    out.put('[');
    const auto &data = bo->v;
    for (size_t i = 0; i < data.size(); i++) {
        if (i) {
            out.put(',');
        }
        out.put_int(static_cast<int64_t>(data[i]));
    }
    out.put(']');
}

NARI_ATTR_NOINLINE static bool json_serialize_array_rest(const ArrayObj *ao, const Value *els, size_t start_i, size_t n, JsonOutBuf &out, JsonSeenStack &seen) {
    if (!seen.enter(ao)) {
        return false;
    }
    for (size_t i = start_i; i < n; i++) {
        if (i) {
            out.put(',');
        }
        if (!value_to_json_buf(els[i], out, seen)) {
            return false;
        }
    }
    out.put(']');
    seen.leave();
    return true;
}

static NARI_ALWAYS_INLINE bool json_serialize_array_fast(const ArrayObj *ao, JsonOutBuf &out, JsonSeenStack &seen) {
    if (NARI_UNLIKELY(seen.len >= kJsonMaxDepth)) {
        return false;
    }
    out.put('[');
    const Value *els = ao->v.data();
    const size_t n = ao->v.size();
    for (size_t i = 0; i < n; i++) {
        if (NARI_UNLIKELY(!els[i].is_int())) {
            return json_serialize_array_rest(ao, els, i, n, out, seen);
        }
        if (i) {
            out.put(',');
        }
        out.put_int(els[i].get_int());
    }
    out.put(']');
    return true;
}

static inline bool value_to_json_buf_field(const Value &v, JsonOutBuf &out, JsonSeenStack &seen) {
    if (v.is_int()) {
        out.put_int(v.get_int());
        return true;
    }
    if (v.is_heap()) {
        const HeapHeader *h = v.heap_ptr();
        if (h->type_tag == ValueTag::String) {
            const auto *so = static_cast<const StringObj *>(h);
            out.put_escaped_string_sv(so->cached_data, so->cached_len);
            return true;
        }
        if (h->type_tag == ValueTag::Array) {
            return json_serialize_array_fast(static_cast<const ArrayObj *>(h), out, seen);
        }
        return value_to_json_buf(v, out, seen);
    }
    if (v.is_bool()) {
        if (v.get_bool()) {
            out.put_bytes("true", 4);
        } else {
            out.put_bytes("false", 5);
        }
        return true;
    }
    if (v.is_none()) {
        out.put_bytes("null", 4);
        return true;
    }
    json_put_float_slow(v.get_float(), out);
    return true;
}

static bool value_to_json_buf(const Value &v, JsonOutBuf &out, JsonSeenStack &seen) {
    if (NARI_LIKELY(v.is_heap())) {
        const HeapHeader *h = v.heap_ptr();
        switch (h->type_tag) {
            case ValueTag::Object: {
                if (NARI_UNLIKELY(!seen.enter(h))) {
                    return false;
                }
                out.put('{');
                const auto *o = static_cast<const ObjectObj *>(h);
                if (NARI_LIKELY(!o->dict_mode)) {
                    const ObjectShape *sh = o->shape;
                    const size_t n_named = sh->field_ids.size();
                    if (NARI_UNLIKELY(sh->json_key_slices.size() != n_named)) {
                        json_init_shape_keys(sh);
                    }
                    const size_t n = std::min(n_named, o->fields.size());
                    const Value *fvals = o->fields.data();
                    const char *arena = sh->json_key_arena.data();
                    const ObjectShape::JsonKeySlice *slices = sh->json_key_slices.data();
                    for (size_t i = 0; i < n; i++) {
                        out.put_bytes(arena + slices[i].off, slices[i].len);
                        if (NARI_UNLIKELY(!value_to_json_buf_field(fvals[i], out, seen))) {
                            return false;
                        }
                    }
                } else {
                    if (!json_serialize_dict_object(o, out, seen)) {
                        return false;
                    }
                }
                out.put('}');
                seen.leave();
                return true;
            }
            case ValueTag::String: {
                const auto *so = static_cast<const StringObj *>(h);
                out.put_escaped_string_sv(so->cached_data, so->cached_len);
                return true;
            }
            case ValueTag::Array:
                return json_serialize_array_fast(static_cast<const ArrayObj *>(h), out, seen);
            case ValueTag::Bytes:
                json_serialize_bytes(static_cast<const BytesObj *>(h), out);
                return true;
            case ValueTag::ClassInstance:
                return json_serialize_class_instance(static_cast<const ClassInstance *>(h), out, seen);
            default:
                out.put_bytes("null", 4);
                return true;
        }
    }
    if (v.is_int()) {
        out.put_int(v.get_int());
        return true;
    }
    if (v.is_bool()) {
        if (v.get_bool()) {
            out.put_bytes("true", 4);
        } else {
            out.put_bytes("false", 5);
        }
        return true;
    }
    if (v.is_none()) {
        out.put_bytes("null", 4);
        return true;
    }
    json_put_float_slow(v.get_float(), out);
    return true;
}

// __json_stringify(value[, indent]) -> Result<string, Error>
Value ScriptRuntime::builtin_json_stringify(Value *argvals, size_t argc, const CallExpr *) {
    if (argc < 1) {
        return make_ok(Value::make_string("null"));
    }
    int indent = -1;
    if (argc >= 2) {
        if (argvals[1].is_int()) {
            indent = static_cast<int>(argvals[1].get_int());
        } else if (argvals[1].is_float()) {
            indent = static_cast<int>(argvals[1].get_float());
        }
    }
    // compact output serializes directly from the Value, no DOM in between
    if (indent < 0) {
        JsonSeenStack seen_stack;
        JsonOutBuf out;
        if (!value_to_json_buf(argvals[0], out, seen_stack)) {
            return make_error_result("InvalidInputError", "TypeError: JSON.stringify: cyclic or too deeply nested structure");
        }
        return make_ok(Value::make_string_sv(out.data(), out.size()));
    }
    // reused across calls to avoid a per-stringify allocation
    static thread_local std::vector<const void *> seen;
    seen.clear();
    bool ok = true;
    // Nari strings can carry arbitrary bytes.
    // The pretty-printer replaces invalid UTF-8 with U+FFFD.
    JsonValue j;
    if (!value_to_jdom(argvals[0], j, seen, ok) || !ok) {
        return make_error_result("InvalidInputError", "TypeError: JSON.stringify: cyclic or too deeply nested structure");
    }
    return make_ok(Value::make_string(j.dump(indent)));
}

bool ScriptRuntime::json_stringify_compact_direct(const Value &val, Value &out_str) {
    JsonSeenStack seen_stack;
    JsonOutBuf out;
    if (NARI_UNLIKELY(!value_to_json_buf(val, out, seen_stack))) {
        return false;
    }
    out_str = Value::make_string_sv(out.data(), out.size());
    return true;
}

extern "C" {

char *aot_json_buf_put_int(char *cur, int64_t v) {
    if (NARI_LIKELY(static_cast<uint64_t>(v) < 100000000ULL)) {
        static constexpr char digits200[201] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                               "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                               "8081828384858687888990919293949596979899";
        uint32_t u = static_cast<uint32_t>(v);
        auto emit_4 = [&](uint32_t x, char *dst) {
            uint32_t q = x / 100;
            uint32_t r = x - q * 100;
            std::memcpy(dst, digits200 + q * 2, 2);
            std::memcpy(dst + 2, digits200 + r * 2, 2);
        };
        if (u < 10) {
            *cur++ = static_cast<char>('0' + u);
        } else if (u < 100) {
            std::memcpy(cur, digits200 + u * 2, 2);
            cur += 2;
        } else if (u < 1000) {
            uint32_t q = u / 100;
            uint32_t r = u - q * 100;
            *cur++ = static_cast<char>('0' + q);
            std::memcpy(cur, digits200 + r * 2, 2);
            cur += 2;
        } else if (u < 10000) {
            emit_4(u, cur);
            cur += 4;
        } else {
            uint32_t hi = u / 10000;
            uint32_t lo = u - hi * 10000;
            if (hi < 10) {
                *cur++ = static_cast<char>('0' + hi);
            } else if (hi < 100) {
                std::memcpy(cur, digits200 + hi * 2, 2);
                cur += 2;
            } else if (hi < 1000) {
                uint32_t q = hi / 100;
                uint32_t r = hi - q * 100;
                *cur++ = static_cast<char>('0' + q);
                std::memcpy(cur, digits200 + r * 2, 2);
                cur += 2;
            } else {
                emit_4(hi, cur);
                cur += 4;
            }
            emit_4(lo, cur);
            cur += 4;
        }
        return cur;
    }
    return nari_small_num::format_i64(cur, v);
}

char *aot_json_buf_put_str(char *cur, char *end, uint64_t str_bits) {
    Value sv = Value::from_raw(str_bits);
    if (NARI_UNLIKELY(!sv.is_string())) {
        return nullptr;
    }
    const auto *so = static_cast<const StringObj *>(sv.heap_ptr());
    const char *data = so->cached_data;
    const size_t sz = so->cached_len;
    if (NARI_UNLIKELY(static_cast<size_t>(end - cur) < sz + 2)) {
        return nullptr;
    }
    const char *stop = json_scan_clean_simd(data, data + sz);
    if (NARI_UNLIKELY(stop != data + sz)) {
        return nullptr;
    }
    *cur++ = '"';
    if (NARI_LIKELY(sz <= 16)) {
        if (sz >= 8) {
            uint64_t a, b;
            std::memcpy(&a, data, 8);
            std::memcpy(&b, data + sz - 8, 8);
            std::memcpy(cur, &a, 8);
            std::memcpy(cur + sz - 8, &b, 8);
        } else if (sz >= 4) {
            uint32_t a, b;
            std::memcpy(&a, data, 4);
            std::memcpy(&b, data + sz - 4, 4);
            std::memcpy(cur, &a, 4);
            std::memcpy(cur + sz - 4, &b, 4);
        } else {
            for (size_t i = 0; i < sz; ++i) {
                cur[i] = data[i];
            }
        }
    } else {
        std::memcpy(cur, data, sz);
    }
    cur += sz;
    *cur++ = '"';
    return cur;
}

uint64_t aot_make_string_from_buf(const char *data, uint64_t len) {
    return Value::make_string_sv(data, static_cast<size_t>(len)).raw_bits();
}

// descriptor layout shared with the LLVM emitter
struct AotJsonFieldDesc {
    const char *prefix;
    uint32_t prefix_len;
    uint8_t kind;
    uint8_t arr_len;
    uint16_t out_offset;
};

static NARI_ALWAYS_INLINE bool aot_json_parse_u64(const char *&p, const char *end, int64_t &out) noexcept {
    if (NARI_UNLIKELY(p >= end)) {
        return false;
    }
    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
        if (NARI_UNLIKELY(p >= end)) {
            return false;
        }
    }
    unsigned char d = static_cast<unsigned char>(*p - '0');
    if (NARI_UNLIKELY(d > 9)) {
        return false;
    }
    if (d == 0) {
        p++;
        if (NARI_UNLIKELY(p < end && static_cast<unsigned char>(*p - '0') <= 9)) {
            return false;
        }
        if (NARI_UNLIKELY(p < end && (*p == '.' || *p == 'e' || *p == 'E'))) {
            return false;
        }
        out = 0;
        return true;
    }
    uint64_t val = d;
    p++;
    while (p < end) {
        unsigned char c = static_cast<unsigned char>(*p - '0');
        if (c > 9) {
            break;
        }
        if (NARI_UNLIKELY(val > 14073748835532ULL)) {
            return false; // keep within Int48
        }
        val = val * 10 + c;
        p++;
    }
    if (NARI_UNLIKELY(p < end && (*p == '.' || *p == 'e' || *p == 'E'))) {
        return false;
    }
    out = neg ? -static_cast<int64_t>(val) : static_cast<int64_t>(val);
    return true;
}

int32_t aot_json_parse_scalar_raw(uint64_t str_bits, const void *descs_ptr, uint32_t n_fields, int64_t *out) {
    Value sv = Value::from_raw(str_bits);
    if (NARI_UNLIKELY(!sv.is_string())) {
        return 0;
    }
    const auto *so = static_cast<const StringObj *>(sv.heap_ptr());
    const char *p = so->cached_data;
    const char *end = p + so->cached_len;
    const auto *descs = static_cast<const AotJsonFieldDesc *>(descs_ptr);
    for (uint32_t i = 0; i < n_fields; ++i) {
        const AotJsonFieldDesc &fd = descs[i];
        const size_t plen = fd.prefix_len;
        if (NARI_UNLIKELY(static_cast<size_t>(end - p) < plen || !json_eq_short(p, fd.prefix, plen))) {
            return 0;
        }
        p += plen;
        switch (fd.kind) {
            case 0: { // Int
                if (NARI_UNLIKELY(!aot_json_parse_u64(p, end, out[fd.out_offset]))) {
                    return 0;
                }
                break;
            }
            case 1: { // Bool
                if (static_cast<size_t>(end - p) >= 4 && std::memcmp(p, "true", 4) == 0) {
                    out[fd.out_offset] = 1;
                    p += 4;
                } else if (static_cast<size_t>(end - p) >= 5 && std::memcmp(p, "false", 5) == 0) {
                    out[fd.out_offset] = 0;
                    p += 5;
                } else {
                    return 0;
                }
                break;
            }
            case 2: { // validate clean JSON string without allocating StringObj
                if (NARI_UNLIKELY(p >= end || *p != '"')) {
                    return 0;
                }
                p++;
                const char *stop = json_scan_clean_simd(p, end);
                if (NARI_UNLIKELY(stop >= end || *stop != '"')) {
                    return 0;
                }
                p = stop + 1;
                break;
            }
            case 3: { // IntArray
                if (NARI_UNLIKELY(p >= end || *p != '[')) {
                    return 0;
                }
                p++;
                for (uint32_t k = 0; k < fd.arr_len; ++k) {
                    if (k > 0) {
                        if (NARI_UNLIKELY(p >= end || *p != ',')) {
                            return 0;
                        }
                        p++;
                    }
                    if (NARI_UNLIKELY(!aot_json_parse_u64(p, end, out[fd.out_offset + k]))) {
                        return 0;
                    }
                }
                if (NARI_UNLIKELY(p >= end || *p != ']')) {
                    return 0;
                }
                p++;
                break;
            }
            default:
                return 0;
        }
    }
    if (NARI_UNLIKELY(p >= end || *p != '}' || p + 1 != end)) {
        return 0;
    }
    return 1;
}

} // extern "C"
