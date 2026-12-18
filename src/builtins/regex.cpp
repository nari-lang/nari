// Regex builtins
#include "common.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>

Value ScriptRuntime::builtin_regex_new(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 1 || !argvals[0].is_string()) {
        return runtime_fatal("TypeError: 'Regex.new' expects a pattern string", call);
    }
    std::string pattern = argvals[0].get_string();
    std::string flags;
    if (argc >= 2 && argvals[1].is_string()) {
        flags = argvals[1].get_string();
    }
    // clang-format off: clang-format mangles these into invalid JS
    int ok = EM_ASM_INT(
        {
            try {
                new RegExp(UTF8ToString($0), UTF8ToString($1));
                return 1;
            } catch (e) {
                return 0;
            }
        },
        pattern.c_str(), flags.c_str()
    );
    // clang-format on
    if (!ok) {
        return make_err(Value::make_string("RegexError: invalid pattern"));
    }
    return make_ok(Value::make_regex(std::move(pattern), std::move(flags)));
}

Value ScriptRuntime::builtin_regex_test(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 2) {
        return runtime_fatal("TypeError: 'test' requires a string argument", call);
    }
    if (!argvals[0].is_regex()) {
        return runtime_fatal("TypeError: 'test' called on non-regex", call);
    }
    if (!argvals[1].is_string()) {
        return Value::make_bool(false);
    }
    const RegexObj *re_obj = argvals[0].get_regex();
    const std::string &subject = argvals[1].get_string();
    // clang-format off: clang-format mangles these into invalid JS
    int matched = EM_ASM_INT(
        {
            try {
                var re = new RegExp(UTF8ToString($0), UTF8ToString($1).replace(/[gy]/g, ""));
                return re.test(UTF8ToString($2)) ? 1 : 0;
            } catch (e) {
                return 0;
            }
        },
        re_obj->pattern.c_str(), re_obj->flags.c_str(), subject.c_str()
    );
    // clang-format on
    return Value::make_bool(matched != 0);
}

Value ScriptRuntime::builtin_regex_exec(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 2) {
        return runtime_fatal("TypeError: 'exec' requires a string argument", call);
    }
    if (!argvals[0].is_regex()) {
        return runtime_fatal("TypeError: 'exec' called on non-regex", call);
    }
    if (!argvals[1].is_string()) {
        return Value::none();
    }
    const RegexObj *re_obj = argvals[0].get_regex();
    const std::string &subject = argvals[1].get_string();
    // clang-format off: clang-format mangles these into invalid JS
    int count = EM_ASM_INT(
        {
            try {
                var re = new RegExp(UTF8ToString($0), UTF8ToString($1).replace(/[gy]/g, ""));
                var m = re.exec(UTF8ToString($2));
                if (!m) {
                    globalThis.__nari_re_m = null;
                    return -1;
                }
                globalThis.__nari_re_m = m;
                return m.length;
            } catch (e) {
                globalThis.__nari_re_m = null;
                return -1;
            }
        },
        re_obj->pattern.c_str(), re_obj->flags.c_str(), subject.c_str()
    );
    // clang-format on
    if (count < 0) {
        return Value::none();
    }
    // clang-format off: clang-format mangles these into invalid JS
    int idx = EM_ASM_INT({ return globalThis.__nari_re_m ? globalThis.__nari_re_m.index : 0; });
    // clang-format on
    auto get_group = [](int i) -> Value {
        // clang-format off: clang-format mangles these into invalid JS
        char *ptr = reinterpret_cast<char *>(EM_ASM_INT(
            {
                var m = globalThis.__nari_re_m;
                if (!m || m[$0] === undefined) {
                    return 0;
                }
                var s = String(m[$0]);
                var len = lengthBytesUTF8(s) + 1;
                var buf = _malloc(len);
                stringToUTF8(s, buf, len);
                return buf;
            },
            i
        ));
        // clang-format on
        if (!ptr) {
            return Value::none();
        }
        std::string s(ptr);
        std::free(ptr);
        return Value::make_string(std::move(s));
    };
    Value result = Value::make_object();
    ObjectObj *res_oobj = result.get_obj_ptr();
    Value full = get_group(0);
    res_oobj->set_field("value", full);
    res_oobj->set_field("index", Value::make_int(static_cast<int64_t>(idx)));
    Value groups = Value::make_array();
    auto &arr = groups.get_array();
    arr.push_back(full);
    for (int i = 1; i < count; ++i) {
        arr.push_back(get_group(i));
    }
    res_oobj->set_field("groups", groups);
    // clang-format off: clang-format mangles these into invalid JS
    EM_ASM({ globalThis.__nari_re_m = null; });
    // clang-format on
    return result;
}

#else

#define SRELL_NO_THROW
#include "../../thirdparty/srell.hpp"

// Build SRELL syntax_option from a flags string
static srell::regex_constants::syntax_option_type srell_flags_from_string(const std::string &flags) {
    using namespace srell::regex_constants;
    syntax_option_type opts = ECMAScript;
    for (char f : flags) {
        if (f == 'i') {
            opts = opts | icase;
        }
        if (f == 'm') {
            opts = opts | multiline;
        }
        if (f == 's') {
            opts = opts | dotall;
        }
        // g, u, v, y are silently accepted (global/sticky handled by caller)
    }
    return opts;
}

// Regex.new(pattern, flags?) -> Result<regex, string>.
// Validates pattern by attempting to compile it. Returns Err(RegexError message) on malformed input.
Value ScriptRuntime::builtin_regex_new(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 1 || !argvals[0].is_string()) {
        return runtime_fatal("TypeError: 'Regex.new' expects a pattern string", call);
    }
    std::string pattern = argvals[0].get_string();
    std::string flags;
    if (argc >= 2 && argvals[1].is_string()) {
        flags = argvals[1].get_string();
    }
    // check up front so that we can easily return a RegexError
    srell::u8cregex re(pattern, srell_flags_from_string(flags));
    if (re.ecode() != 0) {
        return make_err(Value::make_string("RegexError: invalid pattern (srell error " + std::to_string(static_cast<int>(re.ecode())) + ")")
        );
    }
    return make_ok(Value::make_regex(std::move(pattern), std::move(flags)));
}

// Regex.test(string) -> bool
Value ScriptRuntime::builtin_regex_test(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 2) {
        return runtime_fatal("TypeError: 'test' requires a string argument", call);
    }
    if (!argvals[0].is_regex()) {
        return runtime_fatal("TypeError: 'test' called on non-regex", call);
    }
    if (!argvals[1].is_string()) {
        return Value::make_bool(false);
    }
    const RegexObj *re_obj = argvals[0].get_regex();
    const std::string &subject = argvals[1].get_string();
    // srell is built with SRELL_NO_THROW
    srell::u8cregex re(re_obj->pattern, srell_flags_from_string(re_obj->flags));
    srell::u8csmatch m;
    return Value::make_bool(srell::regex_search(subject, m, re));
}

// Regex.exec(string) -> object {match, index, groups:[...]} or null
Value ScriptRuntime::builtin_regex_exec(Value *argvals, size_t argc, const nari::CallExpr *call) {
    if (argc < 2) {
        return runtime_fatal("TypeError: 'exec' requires a string argument", call);
    }
    if (!argvals[0].is_regex()) {
        return runtime_fatal("TypeError: 'exec' called on non-regex", call);
    }
    if (!argvals[1].is_string()) {
        return Value::none(); // null
    }
    const RegexObj *re_obj = argvals[0].get_regex();
    const std::string &subject = argvals[1].get_string();
    // srell is built with SRELL_NO_THROW
    srell::u8cregex re(re_obj->pattern, srell_flags_from_string(re_obj->flags));
    srell::u8csmatch match;
    srell::regex_constants::match_flag_type mflags = srell::regex_constants::match_default;
    if (argc >= 3 && argvals[2].is_bool() && argvals[2].get_bool()) {
        mflags = mflags | srell::regex_constants::match_not_bol;
    }
    if (!srell::regex_search(subject, match, re, mflags)) {
        return Value::none();
    }
    // build result object: { value: str, index: n, groups: [...] }
    Value result = Value::make_object();
    ObjectObj *res_oobj = result.get_obj_ptr();
    res_oobj->set_field("value", Value::make_string(match[0].str()));
    res_oobj->set_field("index", Value::make_int(static_cast<int64_t>(match.position(0))));
    Value groups = Value::make_array();
    auto &arr = groups.get_array();
    for (size_t i = 0; i < match.size(); i++) {
        if (match[i].matched) {
            arr.push_back(Value::make_string(match[i].str()));
        } else {
            arr.push_back(Value::none());
        }
    }
    res_oobj->set_field("groups", groups);
    return result;
}

#endif // __EMSCRIPTEN__
