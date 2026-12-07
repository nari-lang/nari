// JSON builtins (split out of collections.cpp).
#include "common.h"
#include "json_dom.h"

#include <charconv>

// JSON builtins

// max container nesting for JSON serialization; also bounds C-stack recursion.
static constexpr size_t kJsonMaxDepth = 512;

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
static bool value_to_jdom(const Value &v, JsonValue &out, std::vector<const void *> &seen, bool &ok) {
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

    void fail(const char *msg) {
        if (ok) {
            ok = false;
            err = msg;
        }
    }

    void skip_ws() {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) {
            p++;
        }
    }

    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
            if (p >= end) {
                fail("invalid \\u escape");
                return 0;
            }
            char c = *p++;
            v <<= 4;
            if (c >= '0' && c <= '9') {
                v |= static_cast<unsigned>((c - '0'));
            } else if (c >= 'a' && c <= 'f') {
                v |= static_cast<unsigned>((c - 'a' + 10));
            } else if (c >= 'A' && c <= 'F') {
                v |= static_cast<unsigned>((c - 'A' + 10));
            } else {
                fail("invalid hex digit in \\u escape");
                return 0;
            }
        }
        return v;
    }

    static void append_utf8(std::string &out, unsigned cp) {
        if (cp <= 0x7F) {
            out += static_cast<char>(cp);
        } else if (cp <= 0x7FF) {
            out += static_cast<char>((0xC0 | (cp >> 6)));
            out += static_cast<char>((0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out += static_cast<char>((0xE0 | (cp >> 12)));
            out += static_cast<char>((0x80 | ((cp >> 6) & 0x3F)));
            out += static_cast<char>((0x80 | (cp & 0x3F)));
        } else {
            out += static_cast<char>((0xF0 | (cp >> 18)));
            out += static_cast<char>((0x80 | ((cp >> 12) & 0x3F)));
            out += static_cast<char>((0x80 | ((cp >> 6) & 0x3F)));
            out += static_cast<char>((0x80 | (cp & 0x3F)));
        }
    }

    std::string parse_string() {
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
                switch (e) {
                    case '"':
                        out += '"';
                        break;
                    case '\\':
                        out += '\\';
                        break;
                    case '/':
                        out += '/';
                        break;
                    case 'b':
                        out += '\b';
                        break;
                    case 'f':
                        out += '\f';
                        break;
                    case 'n':
                        out += '\n';
                        break;
                    case 'r':
                        out += '\r';
                        break;
                    case 't':
                        out += '\t';
                        break;
                    case 'u': {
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
                                    append_utf8(out, cp);
                                    cp = lo;
                                }
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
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
        if (NARI_UNLIKELY(
                static_cast<size_t>(end - p) < size + 2 || *p != '"' || p[size + 1] != '"' || std::memcmp(p + 1, expected.data(), size) != 0
            )) {
            return false;
        }
        p += size + 2;
        return true;
    }

    Value parse_string_value() {
        // Fast path: unescaped string directly to StringObj without temporary std::string.
        const char *q = p + 1;
        const char *run = q;
        while (q < end && *q != '"' && *q != '\\' && static_cast<unsigned char>(*q) >= 0x20) {
            q++;
        }
        if (NARI_LIKELY(q < end && *q == '"')) {
            p = q + 1;
            return Value::make_string_sv(run, static_cast<size_t>(q - run));
        }
        return Value::make_string(parse_string());
    }

    Value parse_number() {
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

    Value parse_array() {
        p++; // '['
        skip_ws();
        if (p < end && *p == ']') {
            p++;
            return Value::make_array(nullptr, 0);
        }
        constexpr size_t kInlineArr = 16;
        Value iv[kInlineArr];
        size_t count = 0;
        std::vector<Value> overflow;
        while (ok) {
            Value v = parse_value();
            if (!ok) {
                break;
            }
            if (NARI_LIKELY(overflow.empty() && count < kInlineArr)) {
                iv[count++] = std::move(v);
            } else {
                if (overflow.empty()) {
                    overflow.reserve(32);
                    for (size_t i = 0; i < count; i++) {
                        overflow.push_back(std::move(iv[i]));
                    }
                }
                overflow.push_back(std::move(v));
            }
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
        if (NARI_LIKELY(overflow.empty())) {
            return Value::make_array(iv, count);
        }
        return Value::make_array(std::move(overflow));
    }

    Value parse_object() {
        p++; // '{'
        skip_ws();
        if (p < end && *p == '}') {
            p++;
            return Value::make_object();
        }

        // Collect values first so a shape hit builds the ObjectObj in one shot
        // with zero key std::string allocations or field interning.
        constexpr size_t kInline = 12;
        Value iv[kInline];
        std::vector<Value> overflow_vals;
        std::vector<std::string> slow_keys;
        size_t count = 0;

        // Pick a candidate shape from recent_shapes by matching the first key.
        const ObjectShape *expected_shape = nullptr;
        bool shape_matches = false;
        bool shape_has_prefixes = false;
        if (recent_shapes && p < end && *p == '"') {
            for (size_t si = 0; si < kRecentShapes; si++) {
                const ObjectShape *cand = recent_shapes[si];
                if (!cand) {
                    break;
                }
                if (cand->json_key_prefixes.size() == cand->field_ids.size() && !cand->json_key_prefixes.empty()) {
                    const std::string &kp0 = cand->json_key_prefixes[0]; // "\"key\":"
                    const size_t klen = kp0.size() - 1;                  // "\"key\""
                    if (static_cast<size_t>(end - p) >= klen && std::memcmp(p, kp0.data(), klen) == 0) {
                        expected_shape = cand;
                        shape_matches = true;
                        shape_has_prefixes = true;
                        break;
                    }
                } else if (shape_keys_clean(cand)) {
                    const std::string &k0 = cand->name_at(0);
                    const size_t sz = k0.size();
                    if (static_cast<size_t>(end - p) >= sz + 2 && p[sz + 1] == '"' && std::memcmp(p + 1, k0.data(), sz) == 0) {
                        expected_shape = cand;
                        shape_matches = true;
                        break;
                    }
                }
            }
        }

        while (ok) {
            skip_ws();
            if (p >= end || *p != '"') {
                fail("expected string key in object");
                break;
            }
            bool matched_colon = false;
            if (NARI_LIKELY(shape_matches && count < expected_shape->field_ids.size())) {
                if (NARI_LIKELY(shape_has_prefixes)) {
                    const std::string &kp = expected_shape->json_key_prefixes[count];
                    const char *kdata = count ? kp.data() + 1 : kp.data();
                    const size_t klen = count ? kp.size() - 1 : kp.size(); // "\"key\":"
                    if (NARI_LIKELY(static_cast<size_t>(end - p) >= klen && std::memcmp(p, kdata, klen) == 0)) {
                        p += klen;
                        matched_colon = true;
                    } else if (static_cast<size_t>(end - p) >= klen - 1 && std::memcmp(p, kdata, klen - 1) == 0) {
                        p += klen - 1;
                    } else {
                        slow_keys.reserve(count + 4);
                        for (size_t i = 0; i < count; i++) {
                            slow_keys.push_back(expected_shape->name_at(i));
                        }
                        shape_matches = false;
                        slow_keys.push_back(parse_string());
                    }
                } else if (match_shape_key_clean(expected_shape->name_at(count))) {
                    // Key matched cached shape slot `count`.
                } else {
                    slow_keys.reserve(count + 4);
                    for (size_t i = 0; i < count; i++) {
                        slow_keys.push_back(expected_shape->name_at(i));
                    }
                    shape_matches = false;
                    slow_keys.push_back(parse_string());
                }
            } else {
                if (shape_matches) {
                    slow_keys.reserve(count + 4);
                    for (size_t i = 0; i < count; i++) {
                        slow_keys.push_back(expected_shape->name_at(i));
                    }
                    shape_matches = false;
                }
                slow_keys.push_back(parse_string());
            }
            if (!ok) {
                break;
            }
            if (!matched_colon) {
                skip_ws();
                if (p >= end || *p++ != ':') {
                    fail("expected ':' in object");
                    break;
                }
            }
            Value v = parse_value();
            if (!ok) {
                break;
            }
            if (count < kInline) {
                iv[count] = std::move(v);
            } else {
                overflow_vals.push_back(std::move(v));
            }
            count++;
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

        auto val_at = [&](size_t i) -> Value & { return i < kInline ? iv[i] : overflow_vals[i - kInline]; };

        // Fast path: all keys matched `expected_shape` in order.
        if (NARI_LIKELY(shape_matches && count > 0 && expected_shape->field_ids.size() == count)) {
            ObjectObj *oobj;
            Value *dst;
            if (NARI_LIKELY(count <= ObjectObj::kInlineFieldCap)) {
                oobj = new ObjectObj(expected_shape, static_cast<uint32_t>(count));
                dst = oobj->inline_fields_ptr();
            } else {
                oobj = new ObjectObj(expected_shape);
                dst = oobj->init_fields_uninitialized(static_cast<uint32_t>(count));
                oobj->shape_version = static_cast<uint32_t>(count);
            }
            for (size_t i = 0; i < count; i++) {
                dst[i] = val_at(i);
            }
            GarbageCollector::instance().track_sized(oobj, static_cast<uint32_t>(sizeof(ObjectObj) + count * sizeof(Value)));
            remember_shape(expected_shape);
            return Value::from_raw(Value::NB_HEAP_TAG | reinterpret_cast<uint64_t>(oobj));
        }

        if (shape_matches) {
            slow_keys.reserve(count);
            for (size_t i = 0; i < count; i++) {
                slow_keys.push_back(expected_shape->name_at(i));
            }
        }

        Value obj = Value::make_object();
        ObjectObj *oobj = obj.get_obj_ptr();
        for (size_t i = 0; i < count; i++) {
            oobj->set_field(slow_keys[i], std::move(val_at(i)));
        }
        if (!oobj->dict_mode && !oobj->shape->field_ids.empty()) {
            remember_shape(oobj->shape);
        }
        return obj;
    }

    bool match_lit(const char *lit) {
        size_t n = std::strlen(lit);
        if (static_cast<size_t>(end - p) < n || std::memcmp(p, lit, n) != 0) {
            return false;
        }
        p += n;
        return true;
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
                if (!match_lit("true")) {
                    fail("invalid literal");
                    return Value::none();
                }
                return Value::make_bool(true);
            case 'f':
                if (!match_lit("false")) {
                    fail("invalid literal");
                    return Value::none();
                }
                return Value::make_bool(false);
            case 'n':
                if (!match_lit("null")) {
                    fail("invalid literal");
                    return Value::none();
                }
                return Value::none();
            default:
                return parse_number();
        }
    }
};
} // namespace

// __json_parse(jsonString) -> Result<value, string>
Value ScriptRuntime::builtin_json_parse(Value *argvals, size_t argc, const CallExpr *call) {
    if (argc < 1 || !argvals[0].is_string()) {
        return runtime_fatal("TypeError: JSON.parse requires a string argument", call);
    }
    const std::string &src = argvals[0].get_string();
    // No cross-parse shape cache: a thread_local ObjectShape* would dangle
    // if the shape registry were reset between runs on this thread. The
    // parser still reuses the shape of objects parsed earlier in this call.
    JsonDirectParser jp{ src.data(), src.data() + src.size() };
    jp.recent_shapes = json_shape_cache;
    Value result = jp.parse_value();
    if (jp.ok) {
        jp.skip_ws();
        if (jp.p != jp.end) {
            jp.fail("unexpected trailing characters");
        }
    }
    if (!jp.ok) {
        return make_err(Value::make_string("SyntaxError: JSON.parse failed: " + jp.err));
    }
    return make_ok(result);
}

// append JSON-escaped string contents (no surrounding quotes) to `out`, matching nlohmann's compact dump()
static void json_escape_into(const std::string &s, std::string &out) {
    static const char *hex = "0123456789abcdef";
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
    for (size_t i = clean; i < s.size(); i++) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += hex[(c >> 4) & 0xF];
                    out += hex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
}

// Fast flat char buffer for compact JSON serialization, eliminating per-token
// libc++ std::string::append/push_back PLT calls.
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

    void grow(size_t need) {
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
        std::memcpy(cur, s, n);
        cur += n;
    }

    NARI_ALWAYS_INLINE void put_int(int64_t v) {
        ensure(24);
        if (NARI_LIKELY(v >= 0 && v < 1000000)) {
            static constexpr char kDigits200[201] = "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
                                                    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
                                                    "8081828384858687888990919293949596979899";
            uint32_t u = static_cast<uint32_t>(v);
            if (u < 10) {
                *cur++ = static_cast<char>('0' + u);
            } else if (u < 100) {
                std::memcpy(cur, kDigits200 + u * 2, 2);
                cur += 2;
            } else if (u < 1000) {
                uint32_t q = u / 100;
                uint32_t r = u - q * 100;
                *cur++ = static_cast<char>('0' + q);
                std::memcpy(cur, kDigits200 + r * 2, 2);
                cur += 2;
            } else if (u < 10000) {
                uint32_t q = u / 100;
                uint32_t r = u - q * 100;
                std::memcpy(cur, kDigits200 + q * 2, 2);
                std::memcpy(cur + 2, kDigits200 + r * 2, 2);
                cur += 4;
            } else if (u < 100000) {
                uint32_t q1 = u / 10000;
                uint32_t r1 = u - q1 * 10000;
                uint32_t q2 = r1 / 100;
                uint32_t r2 = r1 - q2 * 100;
                *cur++ = static_cast<char>('0' + q1);
                std::memcpy(cur, kDigits200 + q2 * 2, 2);
                std::memcpy(cur + 2, kDigits200 + r2 * 2, 2);
                cur += 4;
            } else {
                uint32_t q1 = u / 10000;
                uint32_t r1 = u - q1 * 10000;
                uint32_t q2 = r1 / 100;
                uint32_t r2 = r1 - q2 * 100;
                std::memcpy(cur, kDigits200 + q1 * 2, 2);
                std::memcpy(cur + 2, kDigits200 + q2 * 2, 2);
                std::memcpy(cur + 4, kDigits200 + r2 * 2, 2);
                cur += 6;
            }
            return;
        }
        auto res = std::to_chars(cur, cur + 24, v);
        cur = res.ptr;
    }

    void put_escaped_string_quoted(const std::string &s) {
        static const char *hex = "0123456789abcdef";
        const char *data = s.data();
        const size_t sz = s.size();
        size_t clean = 0;
        while (clean < sz) {
            unsigned char c = static_cast<unsigned char>(data[clean]);
            if (NARI_UNLIKELY(c < 0x20 || c == '"' || c == '\\')) {
                break;
            }
            clean++;
        }
        if (NARI_LIKELY(clean == sz)) {
            ensure(sz + 2);
            *cur++ = '"';
            std::memcpy(cur, data, sz);
            cur += sz;
            *cur++ = '"';
            return;
        }
        ensure(clean + 2);
        *cur++ = '"';
        std::memcpy(cur, data, clean);
        cur += clean;
        for (size_t i = clean; i < sz; i++) {
            unsigned char c = static_cast<unsigned char>(data[i]);
            ensure(6);
            switch (c) {
                case '"':
                    cur[0] = '\\';
                    cur[1] = '"';
                    cur += 2;
                    break;
                case '\\':
                    cur[0] = '\\';
                    cur[1] = '\\';
                    cur += 2;
                    break;
                case '\b':
                    cur[0] = '\\';
                    cur[1] = 'b';
                    cur += 2;
                    break;
                case '\f':
                    cur[0] = '\\';
                    cur[1] = 'f';
                    cur += 2;
                    break;
                case '\n':
                    cur[0] = '\\';
                    cur[1] = 'n';
                    cur += 2;
                    break;
                case '\r':
                    cur[0] = '\\';
                    cur[1] = 'r';
                    cur += 2;
                    break;
                case '\t':
                    cur[0] = '\\';
                    cur[1] = 't';
                    cur += 2;
                    break;
                default:
                    if (c < 0x20) {
                        cur[0] = '\\';
                        cur[1] = 'u';
                        cur[2] = '0';
                        cur[3] = '0';
                        cur[4] = hex[(c >> 4) & 0xF];
                        cur[5] = hex[c & 0xF];
                        cur += 6;
                    } else {
                        *cur++ = static_cast<char>(c);
                    }
            }
        }
        put('"');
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
static bool value_to_json_buf(const Value &v, JsonOutBuf &out, std::vector<const void *> &seen) {
    if (v.is_int()) {
        out.put_int(v.get_int());
        return true;
    }
    if (v.is_string()) {
        out.put_escaped_string_quoted(v.get_string());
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
    if (v.is_float()) {
        std::string ftmp;
        append_json_float(ftmp, v.get_float());
        out.put_bytes(ftmp.data(), ftmp.size());
        return true;
    }
    if (v.is_array()) {
        if (!json_enter(seen, v.heap_ptr())) {
            return false;
        }
        out.put('[');
        const auto &a = v.get_array();
        const size_t n = a.size();
        const Value *els = a.data();
        for (size_t i = 0; i < n; i++) {
            if (i) {
                out.put(',');
            }
            if (!value_to_json_buf(els[i], out, seen)) {
                return false;
            }
        }
        out.put(']');
        seen.pop_back();
        return true;
    }
    if (v.is_object()) {
        if (!json_enter(seen, v.heap_ptr())) {
            return false;
        }
        out.put('{');
        const ObjectObj *o = v.get_obj_ptr();
        if (!o->dict_mode) {
            // shape mode: fields[i] is the value for shape->name_at(i).
            // Cache pre-escaped "\"key\":" / ",\"key\":" prefixes on the shape.
            const ObjectShape *sh = o->shape;
            const size_t n_named = sh->field_ids.size();
            if (NARI_UNLIKELY(sh->json_key_prefixes.size() != n_named)) {
                sh->json_key_prefixes.resize(n_named);
                for (size_t i = 0; i < n_named; i++) {
                    std::string &kp = sh->json_key_prefixes[i];
                    kp.clear();
                    if (i) {
                        kp.push_back(',');
                    }
                    kp.push_back('"');
                    json_escape_into(sh->name_at(i), kp);
                    kp.append("\":", 2);
                }
            }
            const size_t n = std::min(n_named, o->fields.size());
            const Value *fvals = o->fields.data();
            const std::string *prefixes = sh->json_key_prefixes.data();
            for (size_t i = 0; i < n; i++) {
                out.put_bytes(prefixes[i].data(), prefixes[i].size());
                if (!value_to_json_buf(fvals[i], out, seen)) {
                    return false;
                }
            }
        } else {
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
        }
        out.put('}');
        seen.pop_back();
        return true;
    }
    if (v.is_bytes()) {
        out.put('[');
        const auto &data = v.get_bytes();
        for (size_t i = 0; i < data.size(); i++) {
            if (i) {
                out.put(',');
            }
            out.put_int(static_cast<int64_t>(data[i]));
        }
        out.put(']');
        return true;
    }
    if (v.is_class_instance()) {
        if (!json_enter(seen, v.heap_ptr())) {
            return false;
        }
        out.put('{');
        const ClassInstance *ci = v.get_class_instance();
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
        seen.pop_back();
        return true;
    }
    out.put_bytes("null", 4);
    return true;
}

// __json_stringify(value[, indent]) -> Result<string, string>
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
    // reused across calls to avoid a per-stringify allocation
    static thread_local std::vector<const void *> seen;
    seen.clear();
    // compact output serializes directly from the Value, no DOM in between
    if (indent < 0) {
        JsonOutBuf out;
        if (!value_to_json_buf(argvals[0], out, seen)) {
            return make_err(Value::make_string("TypeError: JSON.stringify: cyclic or too deeply nested structure"));
        }
        return make_ok(Value::make_string_sv(out.data(), out.size()));
    }
    bool ok = true;
    // Nari strings can carry arbitrary bytes; the pretty-printer replaces
    // invalid UTF-8 with U+FFFD. Allocation failure aborts process-wide via
    // the new_handler installed in main.
    JsonValue j;
    if (!value_to_jdom(argvals[0], j, seen, ok) || !ok) {
        return make_err(Value::make_string("TypeError: JSON.stringify: cyclic or too deeply nested structure"));
    }
    return make_ok(Value::make_string(j.dump(indent)));
}
