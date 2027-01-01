// VM instruction dispatch
#include "ast.h"
#include "bytecode.h"
#include "common_data.h"
#include "compiler_support.h"
#include "debugger.h"
#include "gdb_bridge.h"
#include "int_overflow.h"
#include "parser_api.h"
#include "runtime.h"
#include "util.h"
#ifndef DISABLE_JIT
#include "jit_helpers.h"
#endif
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
#include "jit/runtime/session.h"
#endif
#include <algorithm>
#include <cassert>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>

// returns the number of nested FFI callback frames currently active on this thread.
extern "C" int ffi_reentry_depth();

#ifdef NARI_AOT_NO_INTERPRETER
extern "C" uint64_t nari_aot_run_start(void *) __attribute__((weak));
extern "C" uint64_t nari_aot_run_stdlib_init(void *) __attribute__((weak));
#endif

namespace nari {
namespace bytecode {

namespace {

// extract an int64_t from a Value for the bitwise/shift ops
// ints pass through directly, and floats route through safe_double_to_i64
static inline int64_t value_as_int_safe(const Value &v) noexcept {
    return v.is_int() ? v.get_int() : safe_double_to_i64(v.as_number());
}

// Variant tags live outside the field table.
// This is identical to the check the propagation operator itself performs.
static bool is_err_result(const ScriptRuntime &runtime, const Value &v) {
    const uint16_t desc_id = ScriptRuntime::variant_desc_of(v);
    const auto *desc = runtime.variant_descriptor(desc_id);
    return desc && desc->enum_name == "Result" && desc->variant_name == "Err";
}

#ifdef NARI_AOT_NO_INTERPRETER
// An Err that propagates out of the program entry point has no caller.
// The emitter only installs the hook when enum variants can reach the entry.
extern "C" __attribute__((noinline)) bool nari_aot_report_entry_error_impl(const ScriptRuntime *runtime, const Value *v) {
    if (!is_err_result(*runtime, *v)) {
        return false;
    }
    const Value payload = ScriptRuntime::variant_payload_of(*v);
    std::fprintf(stderr, "Error: %s\n", payload.to_string().c_str());
    return true;
}
#else
static bool report_entry_error(const ScriptRuntime &runtime, const Value &v) {
    if (!is_err_result(runtime, v)) {
        return false;
    }
    const Value payload = ScriptRuntime::variant_payload_of(v);
    std::fprintf(stderr, "Error: %s\n", payload.to_string().c_str());
    return true;
}
#endif

// Parses the type string emitted by the compiler (aliases already resolved)
// into a small tree and matches a runtime Value against it.
struct RuntimeType {
    enum class Kind {
        Named,
        Array,
        Union,
        Tuple,
        Object,
        Function
    };
    Kind kind = Kind::Named;
    std::string name;              // Named
    std::vector<RuntimeType> args; // generic args / union members / tuple elems / array elem / function params
    size_t fixed_count = 0;        // Array with [N]
    struct Field;
    std::vector<Field> fields; // Object
};

struct RuntimeType::Field {
    std::string name;
    RuntimeType type;
    bool optional = false;
};

class RuntimeTypeParser {
  public:
    explicit RuntimeTypeParser(const std::string &s) : s_(s) {
    }

    RuntimeType parse() {
        auto t = parse_union();
        return t;
    }

  private:
    const std::string &s_;
    size_t pos_ = 0;

    void skip_ws() {
        while (pos_ < s_.size() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(char c) {
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    static bool is_ident_start(unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c >= 0x80;
    }
    static bool is_ident_char(unsigned char c) {
        return is_ident_start(c) || (c >= '0' && c <= '9') || c == '$';
    }

    std::string parse_ident() {
        skip_ws();
        if (pos_ < s_.size() && (s_[pos_] == '"' || s_[pos_] == '\'')) {
            char quote = s_[pos_++];
            std::string out;
            while (pos_ < s_.size() && s_[pos_] != quote) {
                if (s_[pos_] == '\\' && pos_ + 1 < s_.size()) {
                    ++pos_;
                }
                out += s_[pos_++];
            }
            if (pos_ < s_.size()) {
                ++pos_;
            }
            return out;
        }
        std::string out;
        while (pos_ < s_.size() && is_ident_char(static_cast<unsigned char>(s_[pos_]))) {
            out += s_[pos_++];
        }
        return out;
    }

    size_t matching_paren(size_t open_pos) const {
        int depth = 0;
        for (size_t p = open_pos; p < s_.size(); ++p) {
            if (s_[p] == '(') {
                ++depth;
            }
            if (s_[p] == ')') {
                --depth;
                if (depth == 0) {
                    return p;
                }
            }
        }
        return std::string::npos;
    }

    RuntimeType parse_union() {
        auto first = parse_postfix();
        skip_ws();
        if (pos_ >= s_.size() || s_[pos_] != '|') {
            return first;
        }
        RuntimeType u;
        u.kind = RuntimeType::Kind::Union;
        u.args.push_back(std::move(first));
        while (consume('|')) {
            u.args.push_back(parse_postfix());
        }
        return u;
    }

    RuntimeType parse_postfix() {
        auto base = parse_primary();
        for (;;) {
            skip_ws();
            if (pos_ < s_.size() && s_[pos_] == '[') {
                size_t look = pos_ + 1;
                while (look < s_.size() && (s_[look] == ' ' || s_[look] == '\t')) {
                    ++look;
                }
                bool is_fixed = look < s_.size() && s_[look] >= '0' && s_[look] <= '9';
                RuntimeType arr;
                arr.kind = RuntimeType::Kind::Array;
                arr.args.push_back(std::move(base));
                ++pos_; // consume '['
                if (is_fixed) {
                    size_t count = 0;
                    skip_ws();
                    while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                        count = count * 10 + static_cast<size_t>(s_[pos_++] - '0');
                    }
                    arr.fixed_count = count;
                }
                consume(']');
                base = std::move(arr);
            } else if (pos_ < s_.size() && s_[pos_] == '?') {
                ++pos_;
                RuntimeType u;
                u.kind = RuntimeType::Kind::Union;
                RuntimeType null_t;
                null_t.name = "null";
                u.args.push_back(std::move(base));
                u.args.push_back(std::move(null_t));
                base = std::move(u);
            } else {
                break;
            }
        }
        return base;
    }

    void parse_type_list(std::vector<RuntimeType> &out, char close_ch) {
        if (consume(close_ch)) {
            return;
        }
        for (;;) {
            out.push_back(parse_union());
            if (consume(close_ch)) {
                break;
            }
            if (!consume(',')) {
                consume(close_ch);
                break;
            }
        }
    }

    RuntimeType parse_primary() {
        skip_ws();
        RuntimeType t;
        if (pos_ >= s_.size()) {
            t.name = "any";
            return t;
        }
        char c = s_[pos_];
        if (c == '(') {
            size_t open = pos_;
            size_t close = matching_paren(open);
            size_t after = (close == std::string::npos) ? pos_ : close + 1;
            size_t p = after;
            while (p < s_.size() && (s_[p] == ' ' || s_[p] == '\t')) {
                ++p;
            }
            bool is_function = p + 1 < s_.size() && s_[p] == '=' && s_[p + 1] == '>';
            ++pos_; // consume '('
            if (is_function) {
                t.kind = RuntimeType::Kind::Function;
                while (!consume(')')) {
                    consume('.');
                    consume('.');
                    consume('.');
                    // Optional parameter name: IDENT (':' | '?' ':')
                    size_t save = pos_;
                    std::string maybe_name = parse_ident();
                    skip_ws();
                    if (!maybe_name.empty() && pos_ < s_.size() && s_[pos_] == ':') {
                        ++pos_;
                    } else if (!maybe_name.empty() && pos_ < s_.size() && s_[pos_] == '?') {
                        ++pos_;
                        consume(':');
                    } else {
                        pos_ = save;
                    }
                    t.args.push_back(parse_union());
                    if (!consume(',')) {
                        consume(')');
                        break;
                    }
                }
                consume('=');
                consume('>');
                auto ret = parse_union();
                t.args.push_back(std::move(ret));
                return t;
            }
            auto inner = parse_union();
            consume(')');
            return inner;
        }
        if (c == '[') {
            ++pos_;
            t.kind = RuntimeType::Kind::Tuple;
            parse_type_list(t.args, ']');
            return t;
        }
        if (c == '{') {
            ++pos_;
            t.kind = RuntimeType::Kind::Object;
            if (!consume('}')) {
                for (;;) {
                    RuntimeType::Field f;
                    f.name = parse_ident();
                    skip_ws();
                    if (pos_ < s_.size() && s_[pos_] == '?') {
                        ++pos_;
                        f.optional = true;
                    }
                    consume(':');
                    f.type = parse_union();
                    t.fields.push_back(std::move(f));
                    if (consume(',')) {
                        continue;
                    }
                    if (consume(';')) {
                        continue;
                    }
                    consume('}');
                    break;
                }
            }
            return t;
        }
        t.kind = RuntimeType::Kind::Named;
        t.name = parse_ident();
        if (t.name.empty()) {
            ++pos_; // skip unexpected char, stay lenient
            t.name = "any";
            return t;
        }
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '<') {
            ++pos_;
            parse_type_list(t.args, '>');
        }
        return t;
    }
};

static const Value *runtime_member_value(const Value &val, const std::string &name) {
    if (val.is_object()) {
        const ObjectObj *obj = val.get_obj_ptr();
        return obj ? obj->get_field(name) : nullptr;
    }
    if (val.is_class_instance()) {
        ClassInstancePtr inst = val.get_class_instance();
        return inst ? inst->get_field(name) : nullptr;
    }
    return nullptr;
}

static bool runtime_type_matches(const ScriptRuntime *runtime, const Value &val, const RuntimeType &t);

static bool all_elements_match(const ScriptRuntime *runtime, const Array &arr, const RuntimeType &elem_type) {
    for (size_t i = 0; i < arr.size(); ++i) {
        if (!runtime_type_matches(runtime, arr[i], elem_type)) {
            return false;
        }
    }
    return true;
}

static void collect_object_values(const ObjectObj *obj, std::vector<Value> &values) {
    if (!obj) {
        return;
    }
    for (const auto &key : obj->get_keys()) {
        if (const Value *fv = obj->get_field(key)) {
            values.push_back(*fv);
        }
    }
}

static bool runtime_named_matches(const ScriptRuntime *runtime, const Value &val, const RuntimeType &t) {
    const std::string &name = t.name;
    if (name == "any" || name == "unknown") {
        return true;
    }
    if (name.size() == 1 && name[0] >= 'A' && name[0] <= 'Z') {
        return true; // erased generic type parameter
    }
    if (name == "never") {
        return false;
    }
    if (name == "void" || name == "null") {
        return val.is_none();
    }
    if (is_one_of(name, {"int", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "isize", "char"})) {
        return val.is_int();
    }
    if (is_one_of(name, {"float", "f32", "f64"})) {
        return val.is_float() || val.is_int(); // int widens to float, as in the static checker
    }
    if (name == "number") {
        return val.is_numeric();
    }
    if (name == "string" || name == "cstr") {
        return val.is_string();
    }
    if (name == "bool" || name == "boolean") {
        return val.is_bool();
    }
    if (name == "array" || name == "Array") {
        if (!val.is_array()) {
            return false;
        }
        return t.args.size() != 1 || all_elements_match(runtime, val.get_array(), t.args[0]);
    }
    if (name == "object" || name == "Object") {
        return val.is_object() || val.is_class_instance();
    }
    if (name == "Map" || name == "Record") {
        if (!val.is_object() && !val.is_class_instance()) {
            return false;
        }
        if (t.args.size() >= 2) {
            std::vector<Value> values;
            if (val.is_object()) {
                collect_object_values(val.get_obj_ptr(), values);
            } else {
                // std/collections Map instances keep their entries in a
                // backing-object `store` field; other instances expose their
                // fields directly.
                ClassInstancePtr inst = val.get_class_instance();
                const Value *store = inst ? inst->get_field("store") : nullptr;
                if (store && store->is_object()) {
                    collect_object_values(store->get_obj_ptr(), values);
                } else if (inst) {
                    values.insert(values.end(), inst->field_values.begin(), inst->field_values.end());
                }
            }
            for (const auto &v : values) {
                if (!runtime_type_matches(runtime, v, t.args[1])) {
                    return false;
                }
            }
        }
        return true;
    }
    if (name == "function") {
        return val.is_function() || val.is_delegate();
    }
    if (name == "regex") {
        return val.is_regex();
    }
    if (name == "handle" || name == "Handle") {
        if (!val.is_handle()) {
            return false;
        }
        // A completed handle can verify its awaited payload too. Running I/O
        // handles have no result yet, so only the handle tag is checked now.
        if (t.args.size() == 1) {
            const auto &handle = val.get_handle();
            if (handle && handle->state == HandleData::Completed) {
                return runtime_type_matches(runtime, handle->result, t.args[0]);
            }
        }
        return true;
    }
    if (name == "bytes") {
        return val.is_bytes();
    }
    if (name == "ptr" || name == "pointer") {
        return val.is_handle() || val.is_int() || val.is_none();
    }
    // Enum types: variant objects carry their descriptor.
    if (Parser::get_all_registered_enums().count(name)) {
        if (!runtime) {
            return val.is_object();
        }
        const auto *desc = runtime->variant_descriptor(ScriptRuntime::variant_desc_of(val));
        if (desc) {
            return desc->enum_name == name;
        }
        // Plain-object values built by user-overridden variant constructors
        // carry no descriptor; they are still enum-shaped results.
        return val.is_object();
    }
    // Class types: exact class or a subclass.
    const ClassDecl *klass = Parser::get_registered_class(name);
    if (klass) {
        if (!val.is_class_instance()) {
            return false;
        }
        std::string cur = val.get_class_instance()->class_name;
        for (int guard = 0; guard < 64 && !cur.empty(); ++guard) {
            if (cur == name) {
                return true;
            }
            const ClassDecl *decl = Parser::get_registered_class(cur);
            if (!decl) {
                break;
            }
            cur = decl->parent_name;
        }
        return false;
    }
    // Struct type declarations materialize as objects.
    if (Parser::get_all_registered_types().count(name)) {
        return val.is_object() || val.is_class_instance();
    }
    // Unknown/external type name: stay lenient (forward compatibility).
    return true;
}

static bool runtime_type_matches(const ScriptRuntime *runtime, const Value &val, const RuntimeType &t) {
    switch (t.kind) {
        case RuntimeType::Kind::Named:
            return runtime_named_matches(runtime, val, t);
        case RuntimeType::Kind::Array: {
            if (!val.is_array()) {
                return false;
            }
            const Array &arr = val.get_array();
            if (t.fixed_count > 0 && arr.size() != t.fixed_count) {
                return false;
            }
            return t.args.empty() || all_elements_match(runtime, arr, t.args[0]);
        }
        case RuntimeType::Kind::Union: {
            for (const auto &member : t.args) {
                if (runtime_type_matches(runtime, val, member)) {
                    return true;
                }
            }
            return t.args.empty();
        }
        case RuntimeType::Kind::Tuple: {
            if (!val.is_array()) {
                return false;
            }
            const Array &arr = val.get_array();
            if (arr.size() != t.args.size()) {
                return false;
            }
            for (size_t i = 0; i < t.args.size(); ++i) {
                if (!runtime_type_matches(runtime, arr[i], t.args[i])) {
                    return false;
                }
            }
            return true;
        }
        case RuntimeType::Kind::Object: {
            if (!val.is_object() && !val.is_class_instance()) {
                return false;
            }
            for (const auto &f : t.fields) {
                const Value *fv = runtime_member_value(val, f.name);
                if (!fv) {
                    if (f.optional) {
                        continue;
                    }
                    return false;
                }
                if (!runtime_type_matches(runtime, *fv, f.type)) {
                    return false;
                }
            }
            return true;
        }
        case RuntimeType::Kind::Function:
            return val.is_function() || val.is_delegate();
    }
    return true;
}

std::string value_type_name(const Value &val, bool use_class_name = false) {
    if (val.is_none()) {
        return "null";
    }
    if (val.is_int()) {
        return "int";
    }
    if (val.is_float()) {
        return "float";
    }
    if (val.is_string()) {
        return "string";
    }
    if (val.is_bool()) {
        return "bool";
    }
    if (val.is_array()) {
        return "array";
    }
    if (val.is_object()) {
        return "object";
    }
    if (val.is_function() || val.is_delegate()) {
        return "function";
    }
    if (val.is_regex()) {
        return "regex";
    }
    if (val.is_handle()) {
        return "handle";
    }
    if (val.is_bytes()) {
        return "bytes";
    }
    if (use_class_name && val.is_class_instance()) {
        return val.get_class_instance()->class_name;
    }
    return use_class_name ? "unknown" : "other";
}

void append_string_value(Value &slot, const Value &rhs) {
    if (slot.is_mutable_heap_string()) {
        static_cast<StringObj *>(slot.heap_ptr())->invalidate_field_cache();
        std::string &dst = slot.get_string();
        if (rhs.is_sso()) {
            uint8_t len = rhs.sso_len();
            if (len == 1) {
                dst += rhs.sso_char(0);
            } else if (len > 0) {
                char buf[5];
                for (uint8_t i = 0; i < len; i++) {
                    buf[i] = rhs.sso_char(i);
                }
                dst.append(buf, len);
            }
            return;
        }
        if (rhs.is_string()) {
            dst += rhs.get_string();
            return;
        }
    }
    slot = Value::make_string(slot.to_string() + rhs.to_string());
}

Value normalize_iterable_to_array(const Value &iterable, bool &has_error) {
    if (iterable.is_bytes()) {
        std::vector<Value> elements;
        const auto &data = iterable.get_bytes();
        elements.reserve(data.size());
        for (uint8_t byte : data) {
            elements.push_back(Value::make_int(static_cast<int64_t>(byte)));
        }
        return Value::make_array(std::move(elements));
    }
    if (iterable.is_array()) {
        return iterable;
    }
    if (iterable.is_object()) {
        const ObjectObj *oobj = iterable.get_obj_ptr();
        std::vector<Value> keys;
        for (const auto &name : oobj->get_keys()) {
            keys.push_back(Value::make_string(name));
        }
        return Value::make_array(std::move(keys));
    }
    fprintf(stderr, "bytecode: for-each requires an array or object\n");
    has_error = true;
    return Value::make_array();
}

static inline void coerce_float_index(Value &index) {
    if (index.is_float()) {
        double f = index.get_float();
        if (f == std::floor(f) && !std::isinf(f) && !std::isnan(f) && f >= static_cast<double>(Value::INT48_MIN) &&
            f <= static_cast<double>(Value::INT48_MAX)) {
            index = Value::make_int(static_cast<int64_t>(f));
        }
    }
}

static void exec_pow(Value &a, const Value &b) {
    if (a.is_int() && b.is_int() && b.get_int() >= 0) {
        int64_t result = 1;
        int64_t base = a.get_int();
        int64_t exp = b.get_int();
        bool overflowed = false;
        while (exp > 0) {
            if ((exp & 1) && mul_overflow_i64(result, base, &result)) {
                overflowed = true;
                break;
            }
            exp >>= 1;
            if (exp > 0 && mul_overflow_i64(base, base, &base)) {
                overflowed = true;
                break;
            }
        }
        if (overflowed) {
            a.set_float(std::pow(a.as_number(), b.as_number()));
        } else {
            a.set_int_checked(result);
        }
    } else {
        a.set_float(std::pow(a.as_number(), b.as_number()));
    }
}

static void exec_self_tail_call(VM &vm, uint8_t argc) {
    CallFrame &frame = vm.current_frame();
    FunctionMeta *func = frame.function;
    size_t slot_base = frame.slot_base;
    size_t locals_needed = func->num_locals();
    size_t param_count = func->param_count;

    // Close any open upvalues for this frame before overwriting slots.
    frame.close_upvalues_from(0);

    size_t args_start = vm.stack.size() - argc;
    Value arg_buf[16];
    std::vector<Value> vec_buf;
    Value *new_args;
    if (argc <= 16) {
        for (int i = 0; i < argc; i++) {
            arg_buf[i] = std::move(vm.stack[args_start + i]);
        }
        new_args = arg_buf;
    } else {
        vec_buf.assign(std::make_move_iterator(vm.stack.begin() + args_start), std::make_move_iterator(vm.stack.end()));
        new_args = vec_buf.data();
    }

    vm.stack.resize(slot_base + locals_needed);
    for (int i = 0; i < argc && static_cast<size_t>(i) < param_count; i++) {
        vm.stack[slot_base + i] = std::move(new_args[i]);
    }
    for (size_t i = std::min(static_cast<size_t>(argc), param_count); i < locals_needed; i++) {
        vm.stack[slot_base + i] = Value::none();
    }
#ifdef NARI_AOT_NO_INTERPRETER
    frame.ip = nullptr;
#else
    frame.ip = func->code.data();
#endif
}

static void exec_array_spread(VM &vm, bool &has_error) {
    Value iterable = vm.pop();
    Value &arr_ref = vm.stack[vm.stack.size() - 1];
    if (!arr_ref.is_array()) {
        fprintf(stderr, "OP_ARRAY_SPREAD: expected array\n");
        has_error = true;
        return;
    }
    auto &target = arr_ref.get_array();
    if (iterable.is_bytes()) {
        for (uint8_t byte : iterable.get_bytes()) {
            target.push_back(Value::make_int(static_cast<int64_t>(byte)));
        }
    } else if (iterable.is_array()) {
        auto &src = iterable.get_array();
        target.insert(target.end(), src.begin(), src.end());
    } else {
        fprintf(stderr, "Spread operator requires an iterable (array)\n");
        has_error = true;
    }
}

static void exec_object_spread(VM &vm, bool &has_error) {
    Value source = vm.pop();
    Value &target_ref = vm.stack[vm.stack.size() - 1];
    if (!target_ref.is_object() || !source.is_object()) {
        fprintf(stderr, "OP_OBJECT_SPREAD: expected objects\n");
        has_error = true;
        return;
    }
    ObjectObj *src = source.get_obj_ptr();
    ObjectObj *tgt = target_ref.get_obj_ptr();
    for (const auto &name : src->get_keys()) {
        if (const Value *val = src->get_field(name)) {
            tgt->set_field(name, *val);
        }
    }
}

static Value build_kv_pairs(const Value &iterable, bool &has_error) {
    std::vector<Value> pairs;
    auto push_pair = [&](Value k, Value v) {
        std::vector<Value> pair;
        pair.reserve(2);
        pair.push_back(std::move(k));
        pair.push_back(std::move(v));
        pairs.push_back(Value::make_array(std::move(pair)));
    };
    if (iterable.is_bytes()) {
        const auto &data = iterable.get_bytes();
        pairs.reserve(data.size());
        for (size_t i = 0; i < data.size(); i++) {
            push_pair(Value::make_int(static_cast<int64_t>(i)), Value::make_int(static_cast<int64_t>(data[i])));
        }
    } else if (iterable.is_array()) {
        const auto &arr = iterable.get_array();
        pairs.reserve(arr.size());
        for (size_t i = 0; i < arr.size(); i++) {
            push_pair(Value::make_int(static_cast<int64_t>(i)), arr[i]);
        }
    } else if (iterable.is_object()) {
        const ObjectObj *obj = iterable.get_obj_ptr();
        for (const auto &name : obj->get_keys()) {
            if (const Value *val = obj->get_field(name)) {
                push_pair(Value::make_string(name), *val);
            }
        }
    } else {
        fprintf(stderr, "bytecode: for-each (key, value) requires an array or object\n");
        has_error = true;
    }
    return Value::make_array(std::move(pairs));
}

static const char *set_bytes_index(ByteArray &data, const Value &index, const Value &val) {
    if (!index.is_int()) {
        return "TypeError: bytes index must be an integer";
    }
    if (!val.is_int() || val.get_int() < 0 || val.get_int() > 255) {
        return "TypeError: byte value must be an integer in 0..255";
    }
    int64_t idx = index.get_int();
    if (idx < 0) {
        idx += static_cast<int64_t>(data.size());
    }
    if (idx < 0 || idx >= static_cast<int64_t>(data.size())) {
        return "IndexError: bytes assignment index out of bounds (use push to grow)";
    }
    data[static_cast<size_t>(idx)] = static_cast<uint8_t>(val.get_int());
    return nullptr;
}

static Value format_type_error(const FunctionMeta *fn, const Chunk *chunk, size_t instr_pc, uint8_t ctx_byte, const std::string &expected, const Value &val) {
    std::string actual = value_type_name(val, true);
    const char *ctx_str = ctx_byte == 0 ? "parameter" : ctx_byte == 1 ? "return value" : "variable";
    int src_line = fn ? fn->resolve_line(instr_pc) : 0;
    const std::string fn_name = fn ? fn->display_name() : "";
    const std::string src_file = fn ? fn->source_file_for_pc(chunk->strings, instr_pc) : "";
    std::string loc;
    if (!src_file.empty()) {
        loc = " at '" + (fn_name.empty() ? std::string("<anonymous>") : fn_name) + "' (" + src_file;
        if (src_line > 0) {
            loc += ":" + std::to_string(src_line);
        }
        loc += ")";
    } else if (!fn_name.empty()) {
        loc = " at '" + fn_name + "'";
    }
    return Value::make_string(std::string("TypeError: expected ") + ctx_str + " of type '" + expected + "', got '" + actual + "'" + loc);
}

enum class HandleMemberResult {
    Ok,
    Shutdown,
    Throw,
    Fatal
};

template <typename PumpFn>
static HandleMemberResult eval_handle_member(ScriptRuntime *runtime, Value &obj, const std::string &name, Value &out_val, PumpFn &&pump_io) {
    const auto &handle = obj.get_handle();
    if (!handle) {
        out_val = Value::none();
        return HandleMemberResult::Ok;
    }
    if (name == "await") {
        // obj has been popped from the VM stack; keep it rooted across I/O/GC.
        {
            ScriptRuntime::GcTempRoot root(*runtime);
            root.add(&obj);
            while (handle->state == HandleData::Running && !Runtime::g_shutdown_requested.load()) {
                pump_io();
                if (handle->state == HandleData::Running) {
                    NARI_SLEEP_MILLIS(1);
                }
            }
        }
        if (Runtime::g_shutdown_requested.load()) {
            return HandleMemberResult::Shutdown;
        }
        if (handle->state == HandleData::Failed) {
            out_val = handle->error;
            return HandleMemberResult::Throw;
        }
        out_val = handle->result;
        return HandleMemberResult::Ok;
    }
    if (name == "ready") {
        {
            ScriptRuntime::GcTempRoot root(*runtime);
            root.add(&obj);
            pump_io();
        }
        out_val = Value::make_bool(handle->state != HandleData::Running);
        return HandleMemberResult::Ok;
    }
    if (name == "failed") {
        out_val = Value::make_bool(handle->state == HandleData::Failed);
        return HandleMemberResult::Ok;
    }
    if (name == "error") {
        out_val = handle->error;
        return HandleMemberResult::Ok;
    }
    if (name == "status_code") {
        const Value *sc = handle->result.is_object() ? handle->result.get_obj_ptr()->get_field("status_code") : nullptr;
        out_val = sc ? *sc : Value::none();
        return HandleMemberResult::Ok;
    }
    if (name == "duration") {
        auto end = (handle->state == HandleData::Running) ? std::chrono::steady_clock::now() : handle->end_time;
        out_val = Value::make_int(std::chrono::duration_cast<std::chrono::milliseconds>(end - handle->start_time).count());
        return HandleMemberResult::Ok;
    }
    if (starts_with(name, "__")) {
        out_val = Value::none();
        return HandleMemberResult::Ok;
    }
    return HandleMemberResult::Fatal;
}

static const char *method_receiver_type_name(const Value &ov) {
    if (ov.is_string()) {
        return "string";
    }
    if (ov.is_bytes()) {
        return "bytes";
    }
    if (ov.is_array()) {
        return "array";
    }
    if (ov.is_object()) {
        return "object";
    }
    if (ov.is_int() || ov.is_float()) {
        return "number";
    }
    if (ov.is_bool()) {
        return "boolean";
    }
    if (ov.is_none()) {
        return "null";
    }
    if (ov.is_regex()) {
        return "regex";
    }
    return "value";
}

#ifdef NARI_AOT_NO_INTERPRETER
struct MainEntryRunContext {
    VM *vm;
    FunctionMeta *main_func;
    bool called;
};

static void run_main_entry(void *ctx_ptr) {
    auto &ctx = *static_cast<MainEntryRunContext *>(ctx_ptr);
    VM &vm = *ctx.vm;
#ifndef DISABLE_JIT
    if (ctx.main_func->jit_entry != nullptr && !ctx.called) {
        ctx.called = true;
        auto *prev_captures = vm.jit_captures_raw;
        vm.set_jit_captures_raw(nullptr);
        vm.jit_call_depth++;
        ctx.main_func->jit_entry(&vm);
        vm.jit_call_depth--;
        vm.set_jit_captures_raw(prev_captures);
        if (!vm.stack.empty()) {
            vm.entry_result = vm.stack.back();
            vm.entry_result_set = true;
        }
        return;
    }
#endif
    vm.drain_frames();
}

struct StartEntryRunContext {
    VM *vm;
    uint64_t (*fn)(void *);
    bool called;
    uint64_t result;
};

static void run_start_entry(void *ctx_ptr) {
    auto &ctx = *static_cast<StartEntryRunContext *>(ctx_ptr);
    VM &vm = *ctx.vm;
    vm.entry_result_set = false;
    if (!ctx.called) {
        ctx.called = true;
        ctx.result = ctx.fn(ctx.vm);
    }
    vm.drain_frames();
}
#endif

} // namespace

bool value_matches_runtime_type(const ScriptRuntime *runtime, const Value &val, const std::string &expected) {
    RuntimeType t = RuntimeTypeParser(expected).parse();
    return runtime_type_matches(runtime, val, t);
}

#ifndef NARI_AOT_NO_INTERPRETER
bool VM::dispatch_call_slow(size_t args_base, size_t argc, uint16_t callee_label_idx, bool is_spread) {
    const Value &func_ref = stack[args_base - 1];
    if (!func_ref.is_function()) {
        if (func_ref.is_string()) {
            std::string class_name = func_ref.get_string();
            if (Parser::get_registered_class(class_name)) {
                std::vector<Value> args(stack.begin() + args_base, stack.begin() + args_base + argc);
                stack.resize(args_base - 1);
                VM::push(instantiate_class(class_name, std::move(args)));
                return true;
            }
        }
        if (func_ref.is_delegate()) {
            Value del = stack[args_base - 1];
            Value result = runtime->delegate_call(del, stack.data() + args_base, argc);
            stack.resize(args_base - 1);
            VM::push(std::move(result));
            return true;
        }
        if (is_spread) {
            runtime_panic(Value::make_string("called a non-function value with spread arguments: '" + chunk->strings[callee_label_idx] + "'"));
        } else {
            runtime_panic(Value::make_string(
                "called a non-function value: '" + chunk->strings[callee_label_idx] + "' (type " + value_type_name(func_ref) + ", value " +
                func_ref.to_string() + ")"
            ));
        }
        return false;
    }

    const auto &fn = func_ref.get_function();
    if (frames.size() >= MAX_CALL_DEPTH) {
        Value err = Value::make_string(is_spread ? "Stack Overflow: maximum call-depth exceeded!" : "Stack Overflow: maximum call depth exceeded!");
        return dispatch_throw(err);
    }

    if (fn.jit_func_idx >= 0) {
        call_user_function_stack(static_cast<uint32_t>(fn.jit_func_idx), args_base, argc, fn.captures);
        return true;
    }

    uint32_t fit_idx = 0;
    if (lookup_function_index(fn.name, fit_idx)) {
        fn.jit_func_idx = static_cast<int32_t>(fit_idx);
        call_user_function_stack(fit_idx, args_base, argc, fn.captures);
        return true;
    }

    Value arg_buf[16];
    std::vector<Value> arg_vec;
    Value *args_ptr;
    if (argc <= 16) {
        for (size_t i = 0; i < argc; i++) {
            arg_buf[i] = std::move(stack[args_base + i]);
        }
        args_ptr = arg_buf;
    } else {
        arg_vec.assign(std::make_move_iterator(stack.begin() + args_base), std::make_move_iterator(stack.begin() + args_base + argc));
        args_ptr = arg_vec.data();
    }
    Value func_copy = std::move(stack[args_base - 1]);
    stack.resize(args_base - 1);
    const auto &fn2 = func_copy.get_function();
    if (fn2.variant_id) {
        VM::push(runtime->make_variant_value(fn2.variant_id, args_ptr, argc));
        return true;
    }
    if (fn2.variant_method_fn) {
        Value result = fn2.variant_method_fn(this, fn2.variant_method_id, Value::none(), args_ptr, argc);
        return push_builtin_result(std::move(result));
    }

    ScriptRuntime::BuiltinFn builtin_fn = fn2.jit_builtin_id ? ScriptRuntime::jit_builtin_table()[fn2.jit_builtin_id] : nullptr;
    auto bit = builtin_fn ? builtins.end() : builtins.find(fn2.name);
    if (builtin_fn || bit != builtins.end()) {
        Value result = builtin_fn ? call_builtin_member(builtin_fn, args_ptr, argc) : call_builtin(fn2.name, args_ptr, argc);
        return push_builtin_result(std::move(result));
    }
    fprintf(stderr, "bytecode: unknown function '%s'\n", fn2.name.c_str());
    VM::push(Value::none());
    return true;
}

bool VM::dispatch_callable_value(const Value &func, std::vector<Value> &&args, const Value *receiver, const std::string *fatal_method_name) {
    const FunctionData &fd = func.get_function();
    const std::string &fname = fd.name;
    if (fd.variant_method_fn) {
        Value result = fd.variant_method_fn(this, fd.variant_method_id, receiver ? *receiver : Value::none(), args.data(), args.size());
        return push_builtin_result(std::move(result));
    }
    ScriptRuntime::BuiltinFn builtin_fn = fd.jit_builtin_id ? ScriptRuntime::jit_builtin_table()[fd.jit_builtin_id] : nullptr;
    auto bit = builtin_fn ? builtins.end() : builtins.find(fname);
    if (builtin_fn || bit != builtins.end()) {
        Value result = builtin_fn ? call_builtin_member(builtin_fn, args.data(), args.size()) : call_builtin(fname, args.data(), args.size());
        return push_builtin_result(std::move(result));
    }
    uint32_t fit_idx = 0;
    if (lookup_function_index(fname, fit_idx)) {
        call_user_function(fit_idx, args, nullptr, fd.captures, receiver);
        return true;
    }
    if (fatal_method_name) {
        bytecode_runtime_fatal("Method '" + *fatal_method_name + "' is not callable or is otherwise unknown!", "");
        has_error = true;
        return false;
    }
    VM::push(Value::none());
    return true;
}
#endif

void VM::drain_frames() {
#ifndef NARI_AOT_NO_INTERPRETER
    while (!frames.empty()) {
        if (!execute_instruction()) {
            break;
        }
        size_t code_offset = ip() - current_function()->code.data();
        if (code_offset >= current_function()->code.size()) {
            break;
        }
    }
#endif
}

#ifdef NARI_AOT_NO_INTERPRETER
bool VM::execute_instruction() {
    // The bytecode dispatch loop is compiled out of AOT binaries without the interpreter.
    return false;
}
#else
bool VM::execute_instruction() {
    {
        if (NARI_UNLIKELY(jit_bail)) {
            if (has_error || Runtime::g_shutdown_requested.load()) {
                return false;
            }
            jit_bail = false;
        }
        if (NARI_UNLIKELY(Runtime::g_shutdown_requested.load())) {
            return false;
        }
        if (NARI_UNLIKELY(frames.empty())) {
            return false;
        }
        FunctionMeta *const cur_fn = current_function();
        uint8_t *const insn_base_ptr = ip();
        uint8_t *const code_data_ptr = cur_fn->code.data();
        const size_t insn_pc = static_cast<size_t>((insn_base_ptr - code_data_ptr));
        if (NARI_UNLIKELY(insn_pc >= cur_fn->code.size())) {
            return false;
        }
        if (GarbageCollector::instance().should_collect()) {
            // collect only when the GC has flagged that enough has been allocated.
            // at an instruction boundary the operand stack is at a clean height
            gc_collect_roots();
        }
#ifndef DISABLE_JIT
        // flip from pending -> active if the target PC has been reached.
        if (trace_recorder.pending_record && insn_pc == trace_recorder.target_pc) {
            trace_recorder.pending_record = false;
            trace_recorder.recording = true;
            trace_recorder.type_vstack.clear();
            trace_recorder.steps.clear();
        }
        const bool trace_was_recording = trace_recorder.recording;
        const uint32_t trace_func_idx = trace_was_recording ? cur_fn->self_idx : 0;
#endif

#ifndef NARI_BYTECODE_ONLY
        // Debugger hook
        {
            auto &debug_controller = dbg::DebugController::instance();
            if (debug_controller.enabled()) {
                uint8_t *const dbg_ip = ip();
                FunctionMeta *const dbg_fn = current_function();
                const size_t dbg_pc = dbg_ip - dbg_fn->code.data();
                const int dbg_line = dbg_fn->resolve_line(dbg_pc);
                const std::string dbg_file = dbg::canonicalise_path(dbg_fn->source_file_for_pc(chunk->strings, dbg_pc));
                const bool pending_entry_stop = debug_controller.pending_entry_stop();
                if (debug_controller.should_stop(*this, dbg_pc, frames.size(), dbg_line, dbg_file)) {
                    dbg::StopReason reason;
                    if (!debug_controller.has_fired_first_stop() && pending_entry_stop) {
                        reason = dbg::StopReason::Entry;
                    } else if (debug_controller.has_breakpoint(dbg_file, dbg_line)) {
                        reason = dbg::StopReason::Breakpoint;
                    } else {
                        reason = dbg::StopReason::Step;
                    }
                    debug_controller.mark_first_stop_fired();
                    debug_controller.publish_stop_and_wait(debug_controller.snapshot_frames(*this, reason));
                }
            }
        }
#endif

        OpCode op = static_cast<OpCode>(read_byte());

        switch (op) {
            // stack operations
            case OpCode::OP_LOAD_CONST: {
                uint16_t idx = read_short();
                Constant &c = current_function()->constants[idx];

                switch (c.type) {
                    case Constant::Type::NONE:
                        VM::push(Value::none());
                        break;
                    case Constant::Type::INT:
                        VM::push(Value::make_int(c.as_int));
                        break;
                    case Constant::Type::FLOAT:
                        VM::push(Value::make_float(c.as_float));
                        break;
                    case Constant::Type::STRING:
                        // shared immutable constant -- no per-load alloc/copy
                        VM::push(chunk->get_const_string(c.string_idx));
                        break;
                    case Constant::Type::FUNCTION:
                        // TODO: create function value
                        VM::push(Value::none());
                        break;
                }
                break;
            }

            case OpCode::OP_LOAD_VAR: {
                uint16_t idx = read_short();
                // Check for open upvalue cell first (closure-shared variable)
                if (Value *cell = current_frame().find_open_upvalue(idx)) {
                    VM::push(*cell);
                    break;
                }
                VM::push(stack[current_frame().slot_base + idx]);
                break;
            }

            case OpCode::OP_STORE_VAR: {
                uint16_t idx = read_short();
                Value val = peek();
                stack[current_frame().slot_base + idx] = val;
                // Also update any open upvalue cell so closures see the change
                if (Value *cell = current_frame().find_open_upvalue(idx)) {
                    *cell = val;
                }
                break;
            }

            case OpCode::OP_LOAD_GLOBAL: {
                uint16_t name_idx = read_short();
                if (NARI_LIKELY(name_idx < global_cache_valid.size() && global_cache_valid[name_idx])) {
                    VM::push(global_cache[name_idx]);
                } else {
                    VM::push(get_global(chunk->strings[name_idx]));
                }
                break;
            }

            case OpCode::OP_LOAD_BUILTIN: {
                uint16_t id = read_short();
                VM::push(get_internal_builtin(id));
                break;
            }
            case OpCode::OP_VARIANT_TAG: {
                Value receiver = pop();
                const auto *desc = runtime->variant_descriptor(ScriptRuntime::variant_desc_of(receiver));
                push(desc ? desc->variant_value : Value::none());
                break;
            }
            case OpCode::OP_VARIANT_ENUM: {
                Value receiver = pop();
                const auto *desc = runtime->variant_descriptor(ScriptRuntime::variant_desc_of(receiver));
                push(desc ? desc->enum_value : Value::none());
                break;
            }
            case OpCode::OP_VARIANT_DATA: {
                Value receiver = pop();
                push(ScriptRuntime::variant_payload_of(receiver));
                break;
            }

            case OpCode::OP_STORE_GLOBAL: {
                uint16_t name_idx = read_short();
                const std::string &name = chunk->strings[name_idx];
                set_global(name, peek());
                if (name_idx < global_cache.size()) {
                    global_cache[name_idx] = peek();
                    global_cache_valid[name_idx] = 1;
                }
                break;
            }

            case OpCode::OP_LOAD_CAPTURE: {
                uint16_t idx = read_short();
                auto &captures = current_frame().captures;
                if (captures && idx < captures->size()) {
                    VM::push(*(*captures)[idx]); // dereference cell
                } else {
                    VM::push(Value::none());
                }
                break;
            }

            case OpCode::OP_STORE_CAPTURE: {
                uint16_t idx = read_short();
                auto &captures = current_frame().captures;
                if (captures && idx < captures->size()) {
                    *(*captures)[idx] = peek(); // write through cell
                }
                break;
            }

            case OpCode::OP_POP:
                pop();
                break;

            case OpCode::OP_DUP:
                VM::push(peek());
                break;

            case OpCode::OP_LOAD_NONE:
                VM::push(Value::none());
                break;
            case OpCode::OP_MODULE_ENTRY: {
                size_t marker_pc = static_cast<size_t>(ip() - current_function()->code.data() - 1);
                uint16_t name_idx = read_short();
#ifndef NARI_BYTECODE_ONLY
                if (NARI_UNLIKELY(gdb_nari_active)) {
                    gdb_nari_note_module(*this, chunk->strings[name_idx], marker_pc);
                }
#endif
                break;
            }
            case OpCode::OP_LOAD_TRUE:
                VM::push(Value::make_bool(true));
                break;
            case OpCode::OP_LOAD_FALSE:
                VM::push(Value::make_bool(false));
                break;
            case OpCode::OP_LOAD_ZERO:
                VM::push(Value::make_int(0));
                break;
            case OpCode::OP_LOAD_ONE:
                VM::push(Value::make_int(1));
                break;

            case OpCode::OP_ADD:
                jit_add(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_SUB:
                jit_sub(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_MUL:
                jit_mul(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_DIV:
                jit_div(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_MOD:
                jit_mod(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_POW: {
                Value &b = peek(0);
                Value &a = peek(1);
                exec_pow(a, b);
                stack.pop_back();
                break;
            }

            case OpCode::OP_NEG:
                jit_neg(this); // shared body in jit_helpers.h
                break;

            case OpCode::OP_STR_CONCAT: {
                Value &b = peek(0);
                Value &a = peek(1);
                // Concatenation must not mutate either operand. `LOAD_VAR` produces aliased `Value`
                // copies for heap strings, so in-place append here can corrupt caller
                // locals across nested function calls.
                a = Value::make_string(a.to_string() + b.to_string());
                stack.pop_back();
                break;
            }

            case OpCode::OP_FORMAT_VALUE: {
                uint16_t spec_idx = read_short();
                // shared with jit_format_value(); bool return is JIT-only
                (void)jit_format_value_body(this, spec_idx);
                break;
            }

            // Legacy bytecode: in-place string append to a local variable.
            case OpCode::OP_STR_APPEND_VAR: {
                uint16_t idx = read_short();
                Value rhs = pop();
                auto &frame = current_frame();
                Value *slot_ptr = &stack[frame.slot_base + idx];
                Value *cell = frame.find_open_upvalue(idx);
                if (cell) {
                    slot_ptr = cell;
                }
                append_string_value(*slot_ptr, rhs);
                if (cell) {
                    stack[frame.slot_base + idx] = *cell;
                }
                // copy first since push_back may reallocate the stack vector and invalidate `slot_ptr`
                Value to_push = *slot_ptr;
                VM::push(std::move(to_push));
                break;
            }

            // Legacy bytecode: in-place string append to a global variable.
            case OpCode::OP_STR_APPEND_GLOBAL: {
                uint16_t name_idx = read_short();
                const std::string &name = chunk->strings[name_idx];
                Value rhs = pop();
                // Pop rhs before taking a reference into globals to avoid aliasing
                // if the same variable is also the right-hand side.
                Value &slot = globals[name];
                append_string_value(slot, rhs);
                VM::push(slot);
                if (name_idx < global_cache.size()) {
                    global_cache[name_idx] = slot;
                    global_cache_valid[name_idx] = 1;
                }
                break;
            }

#define NARI_BIN_BIT(opcode, expr)                                                                                                                             \
    case opcode: {                                                                                                                                             \
        int64_t val = value_as_int_safe(peek(0));                                                                                                              \
        stack.pop_back();                                                                                                                                      \
        Value &a = peek(0);                                                                                                                                    \
        int64_t av = value_as_int_safe(a);                                                                                                                     \
        a.set_int(expr);                                                                                                                                       \
        break;                                                                                                                                                 \
    }
                NARI_BIN_BIT(OpCode::OP_BIT_AND, av & val)
                NARI_BIN_BIT(OpCode::OP_BIT_OR, av | val)
                NARI_BIN_BIT(OpCode::OP_BIT_XOR, av ^ val)
                // Mask the shift count to [0, 63]; shift counts >= 64 or < 0
                // would be UB on int64_t. Use unsigned shift to avoid signed left-shift UB.
                NARI_BIN_BIT(OpCode::OP_LSHIFT, static_cast<int64_t>(static_cast<uint64_t>(av) << (val & 63)))
                NARI_BIN_BIT(OpCode::OP_RSHIFT, av >> (val & 63))
#undef NARI_BIN_BIT

            case OpCode::OP_BIT_NOT: {
                Value &a = peek(0);
                int64_t av = value_as_int_safe(a);
                a.set_int(~av);
                break;
            }

            case OpCode::OP_NOT: {
                bool r = !is_truthy(peek(0));
                peek(0).set_bool(r);
                break;
            }

#define NARI_BIN_CMP(opcode, expr)                                                                                                                             \
    case opcode: {                                                                                                                                             \
        Value &b = peek(0);                                                                                                                                    \
        Value &a = peek(1);                                                                                                                                    \
        bool r = (expr);                                                                                                                                       \
        stack.pop_back();                                                                                                                                      \
        a.set_bool(r);                                                                                                                                         \
        break;                                                                                                                                                 \
    }
                NARI_BIN_CMP(OpCode::OP_EQ, Value::values_equal(a, b))
                NARI_BIN_CMP(OpCode::OP_NE, !Value::values_equal(a, b))
                NARI_BIN_CMP(OpCode::OP_LT, Value::values_lt(a, b))
                NARI_BIN_CMP(OpCode::OP_LE, Value::values_le(a, b))
                NARI_BIN_CMP(OpCode::OP_GT, Value::values_gt(a, b))
                NARI_BIN_CMP(OpCode::OP_GE, Value::values_ge(a, b))
#undef NARI_BIN_CMP

            case OpCode::OP_STRICT_EQ:
            case OpCode::OP_STRICT_NE: {
                Value &b = peek(0);
                Value &a = peek(1);
                bool r = Value::values_strict_equal(a, b);
                stack.pop_back();
                a.set_bool(op == OpCode::OP_STRICT_EQ ? r : !r);
                break;
            }

            case OpCode::OP_JUMP: {
                int16_t offset = read_signed_short();
#ifndef DISABLE_JIT
                if (offset < 0 && jit_session &&
                    jit_session->on_backedge(*this, insn_pc, static_cast<size_t>((ip() + offset) - code_data_ptr), trace_was_recording)) {
                    break;
                }
#endif
                ip() += offset;
                break;
            }

            case OpCode::OP_JUMP_IF_FALSE: {
                int16_t offset = read_signed_short();
                if (!is_truthy(peek())) {
                    ip() += offset;
                }
                pop(); // consume condition
                break;
            }

            case OpCode::OP_JUMP_IF_TRUE: {
                int16_t offset = read_signed_short();
                if (is_truthy(peek())) {
                    ip() += offset;
                }
                pop();
                break;
            }

            case OpCode::OP_JUMP_IF_NONE: {
                int16_t offset = read_signed_short();
                if (peek().is_none()) {
                    ip() += offset;
                }
                pop();
                break;
            }

            // functions
            case OpCode::OP_CALL: {
                uint8_t argc = read_byte();
                uint16_t callee_label_idx = read_short();

                // args are already on the stack: stack[args_base .. top-1] (pushed left-to-right).
                // The function value sits just below them at stack[args_base-1].
                size_t args_base = stack.size() - argc;
                const Value &func_ref = stack[args_base - 1];

                // Hot fast path: known bytecode function with cached index.
                if (NARI_LIKELY(func_ref.is_function())) {
                    const auto &fn = func_ref.get_function();
                    if (NARI_LIKELY(fn.jit_func_idx >= 0 && frames.size() < MAX_CALL_DEPTH)) {
                        call_user_function_stack(fn.jit_func_idx, args_base, argc, fn.captures);
                        break;
                    }
                }
                if (!dispatch_call_slow(args_base, argc, callee_label_idx, false)) {
                    return false;
                }
                break;
            }

            case OpCode::OP_SELF_TAIL_CALL:
                exec_self_tail_call(*this, read_byte());
                break;

            case OpCode::OP_RETURN: {
                Value result = pop();

                // remove any try-handlers that were installed INSIDE this frame.
                // handler.frame_depth == frames.size() means the handler was pushed while
                // executing this frame, so it belongs to us and cannot outlive the return.
                while (!try_stack.empty() && try_stack.back().frame_depth >= frames.size()) {
                    try_stack.pop_back();
                }

                // restore to pre-call state
                size_t slot_base = current_frame().slot_base;
                frames.pop_back();

                if (frames.empty()) {
                    // returning from top-level - end execution
                    entry_result = result;
                    entry_result_set = true;
                    VM::push(result);
                    return false;
                }

                // trim stack back to before the call
                stack.resize(slot_base);
                VM::push(result);
                break;
            }

            case OpCode::OP_MAKE_CLOSURE: {
                uint16_t func_idx = read_short();
                uint16_t capture_count = read_short();
                FunctionMeta *func = &chunk->functions[func_idx];
                CapturesList captures;
                CellRef single_cell;
                for (uint16_t i = 0; i < capture_count; i++) {
                    uint8_t source = read_byte();
                    uint16_t idx = read_short();
                    CellRef cell;
                    if (source == 0) {
                        // parent local: get or create cell from parent frame
                        cell = current_frame().get_or_create_cell(idx, stack[current_frame().slot_base + idx]);
                        // keep local in sync with cell
                        stack[current_frame().slot_base + idx] = *cell;
                    } else if (source == 1) {
                        // parent capture: share the same cell
                        auto &parent_caps = current_frame().captures;
                        if (parent_caps && idx < parent_caps->size()) {
                            cell = (*parent_caps)[idx];
                        } else {
                            cell = CellRef::make(Value::none());
                        }
                    } else {
                        // global
                        const std::string &name = chunk->strings[idx];
                        cell = CellRef::make(get_global(name));
                    }
                    if (capture_count == 1 && source != 2) {
                        single_cell = std::move(cell);
                    } else {
                        if (!captures) {
                            captures = make_captures(capture_count);
                        }
                        (*captures)[i] = std::move(cell);
                    }
                }
                if (capture_count == 1 && single_cell) {
                    captures = current_frame().single_capture_cache;
                    if (!captures || captures->size() != 1 || (*captures)[0] != single_cell) {
                        captures = make_captures();
                        captures->push_back(std::move(single_cell));
                        current_frame().single_capture_cache = captures;
                    }
                }
                // create a function value with captures
                Value closure = Value::make_function(func->name);
                closure.get_function().captures = std::move(captures);
                closure.get_function().cache_jit_captures();
                GarbageCollector::instance().track(&closure.get_function(), GarbageCollector::TrackedType::Function);
                closure.get_function().jit_func_idx = static_cast<int32_t>(func_idx);
                closure.get_function().jit_locals_count = chunk->functions[func_idx].num_locals();
                closure.get_function().jit_meta = &chunk->functions[func_idx];
                {
                    const FunctionMeta &m_ = chunk->functions[func_idx];
                    closure.get_function().jit_param_count = static_cast<uint8_t>(m_.param_count);
                    closure.get_function().jit_rest_param_index = static_cast<int8_t>(m_.rest_param_index);
                }
                closure.get_function().jit_inline_kind = func->jit_inline_kind;
                closure.get_function().jit_inline_imm = func->jit_inline_imm;
                VM::push(closure);
                break;
            }

            case OpCode::OP_SPAWN: {
                // sync spawn: collector bookkeeping is not thread-safe, so a real thread would race on shared heap.
                // result is wrapped in a Handle still
                Value func_val = pop();
                auto handle = Value::make_handle_ptr();
                handle->state = HandleData::Running;
                // func_val and the handle are live across call_function_value_sync, which runs nested bytecode.
                // Root them so a collection there can't sweep them. handle_val owns the handle for marking.
                Value handle_val = Value::make_handle(handle);
                {
                    namespace chrono = std::chrono;

                    TempRootScope rs(*this);
                    rs.add(&func_val);
                    rs.add(&handle_val);
                    // No exceptions: every throwing std call reachable from nested
                    // execution was replaced with a non-throwing equivalent, and
                    // allocation failure aborts process-wide via the new_handler.
                    Value result = call_function_value_sync(func_val, {});
                    handle->result = result;
                    handle->end_time = chrono::steady_clock::now();
                    handle->state = HandleData::Completed;
                }
                VM::push(std::move(handle_val));
                break;
            }

            // data structures
            case OpCode::OP_MAKE_ARRAY: {
                uint16_t size = read_short();
                if (stack.size() < size) {
                    fprintf(stderr, "OP_MAKE_ARRAY: stack underflow\n");
                    has_error = true;
                    break;
                }
                std::vector<Value> elements(size);
                // pop in reverse order, fill from back to front
                for (int i = size - 1; i >= 0; i--) {
                    elements[i] = pop();
                }
                VM::push(Value::make_array(std::move(elements)));
                break;
            }

            case OpCode::OP_MAKE_OBJECT: {
                const uint8_t *site = ip(); // stable per-literal key (before operand read)
                uint16_t size = read_short();
                VM::push(make_object_cached(site, size));
                break;
            }

            case OpCode::OP_ARRAY_PUSH: {
                // stack: [..., array, value] -> [..., array (with value appended)]
                Value val = pop();
                Value &arr_ref = stack[stack.size() - 1]; // peek the array
                if (!arr_ref.is_array()) {
                    fprintf(stderr, "OP_ARRAY_PUSH: expected array\n");
                    has_error = true;
                    break;
                }
                arr_ref.get_array().push_back(std::move(val));
                break;
            }

            case OpCode::OP_ARRAY_SPREAD:
                exec_array_spread(*this, has_error);
                break;

            case OpCode::OP_OBJECT_SPREAD:
                exec_object_spread(*this, has_error);
                break;

            case OpCode::OP_OBJECT_SET: {
                // stack: [..., obj, value] + 2-byte key string idx -> [..., obj (with key set)]
                uint16_t key_idx = read_short();
                Value val = pop();
                Value &obj_ref = stack[stack.size() - 1];
                if (!obj_ref.is_object()) {
                    fprintf(stderr, "OP_OBJECT_SET: expected object\n");
                    has_error = true;
                    break;
                }
                const std::string &key = chunk->strings[key_idx];
                obj_ref.get_obj_ptr()->set_field(key, std::move(val));
                break;
            }

            case OpCode::OP_CALL_SPREAD: {
                uint16_t callee_label_idx = read_short();
                // stack: [..., callee, args_array] -> [..., result]
                Value args_arr = pop();
                Value callee = pop();
                if (!args_arr.is_array()) {
                    fprintf(stderr, "OP_CALL_SPREAD: expected args array\n");
                    has_error = true;
                    break;
                }
                auto &args = args_arr.get_array();
                // push callee back, then all args. This sets up the stack like OP_CALL expects
                VM::push(std::move(callee));
                for (auto &a : args) {
                    VM::push(a);
                }
                size_t argc = args.size();
                if (!dispatch_call_slow(stack.size() - argc, argc, callee_label_idx, true)) {
                    return false;
                }
                break;
            }

            case OpCode::OP_MAKE_REGEX: {
                uint16_t pattern_idx = read_short();
                uint16_t flags_idx = read_short();
                const std::string &pattern = chunk->strings[pattern_idx];
                const std::string &flags = chunk->strings[flags_idx];
                VM::push(Value::make_regex(pattern, flags));
                break;
            }

            case OpCode::OP_GET_INDEX: {
#ifndef DISABLE_JIT
                trace_arr_recordable = false;
#endif
                Value index = pop();
                Value obj = pop();

                coerce_float_index(index);
                if (obj.is_bytes()) {
                    const auto &data = obj.get_bytes();
                    if (index.is_int()) {
                        int64_t idx = index.get_int();
                        if (idx >= 0 && idx < static_cast<int64_t>(data.size())) {
                            VM::push(Value::make_int(static_cast<int64_t>(data[static_cast<size_t>(idx)])));
                        } else {
                            VM::push(Value::none());
                        }
                    } else {
                        VM::push(Value::none());
                    }
                } else if (obj.is_array()) {
                    auto *array_obj = static_cast<ArrayObj *>(obj.heap_ptr());
                    auto &arr = array_obj->v;
                    if (index.is_int()) {
                        int64_t idx = index.get_int();
                        if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
                            VM::push(arr[idx]);
#ifndef DISABLE_JIT
                            // Trace-recordable if the loaded element is an int, or an int48-overflow float
                            if (trace_was_recording) {
                                const Value &v = stack.back();
                                trace_arr_recordable = v.is_int() || v.is_float();
                                trace_arr_ptr = obj.heap_ptr();
                                trace_arr_size_bytes = arr.size() * sizeof(Value);
                            }
#endif
                        } else {
                            VM::push(Value::none());
                        }
                    } else {
                        const Value *v = array_obj->get_property(index.to_string());
                        VM::push(v ? *v : Value::none());
                    }
                } else if (obj.is_object()) {
                    const Value *v;
                    if (index.is_string()) {
                        auto *key = static_cast<StringObj *>(index.heap_ptr());
                        if (key->immutable && key->field_id == UINT32_MAX) {
                            key->field_id = intern_field(key->s);
                        }
                        v = key->immutable ? obj.get_obj_ptr()->get_field_by_id(key->field_id) : obj.get_obj_ptr()->get_field(key->s);
                    } else {
                        v = obj.get_obj_ptr()->get_field(index.to_string());
                    }
                    VM::push(v ? *v : Value::none());
                } else if (obj.is_function()) {
                    const Value *v = obj.get_function().get_property(index.to_string());
                    VM::push(v ? *v : Value::none());
                } else if (obj.is_delegate()) {
                    // Delegate get trap. After the object fast path so prop-IC is untouched.
                    VM::push(runtime->delegate_get(obj, index));
                } else if (obj.is_string()) {
                    // String character indexing: returns a 1-char string (auto-SSO).
                    if (index.is_int()) {
                        const std::string &s = obj.get_string();
                        int64_t idx = index.get_int();
                        if (idx >= 0 && idx < static_cast<int64_t>(s.size())) {
                            VM::push(Value::make_string(std::string(1, s[static_cast<size_t>(idx)])));
                        } else {
                            VM::push(Value::none());
                        }
                    } else {
                        VM::push(Value::none());
                    }
                } else {
                    VM::push(Value::none());
                }
                break;
            }

            case OpCode::OP_SET_INDEX: {
#ifndef DISABLE_JIT
                trace_arr_recordable = false;
#endif
                Value val = pop();
                Value index = pop();
                Value obj = pop();

                coerce_float_index(index);
                if (obj.is_bytes()) {
                    if (const char *err = set_bytes_index(obj.get_bytes(), index, val)) {
                        bytecode_runtime_fatal(err, "");
                        has_error = true;
                        return false;
                    }
                } else if (obj.is_array()) {
                    auto *array_obj = static_cast<ArrayObj *>(obj.heap_ptr());
                    auto &arr = array_obj->v;
                    if (index.is_int()) {
                        int64_t idx = index.get_int();
                        int64_t orig_idx = idx;
                        if (idx < 0) {
                            idx += static_cast<int64_t>(arr.size());
                        }
                        if (idx >= 0 && idx < static_cast<int64_t>(arr.size())) {
                            arr[idx] = val;
#ifndef DISABLE_JIT
                            // in-bounds int-array int-store: trace-recordable.
                            if (trace_was_recording && orig_idx >= 0 && (val.is_int() || val.is_float())) {
                                trace_arr_recordable = true;
                                trace_arr_ptr = obj.heap_ptr();
                                trace_arr_size_bytes = arr.size() * sizeof(Value);
                            }
#endif
                        } else if (idx >= static_cast<int64_t>(arr.size()) && idx < 10000000) {
                            arr.resize(static_cast<size_t>(idx) + 1, Value::none());
                            arr[idx] = val;
                        }
                    } else {
                        array_obj->set_property(index.to_string(), val);
                    }
                } else if (obj.is_object()) {
                    if (index.is_string()) {
                        auto *key = static_cast<StringObj *>(index.heap_ptr());
                        if (key->immutable && key->field_id == UINT32_MAX) {
                            key->field_id = intern_field(key->s);
                        }
                        if (key->immutable) {
                            obj.get_obj_ptr()->set_field_by_id(key->field_id, val);
                        } else {
                            obj.get_obj_ptr()->set_field(key->s, val);
                        }
                    } else {
                        obj.get_obj_ptr()->set_field(index.to_string(), val);
                    }
                } else if (obj.is_function()) {
                    obj.get_function().set_property(index.to_string(), val);
                } else if (obj.is_delegate()) {
                    // Delegate set trap. After the object fast path so prop-IC is untouched.
                    runtime->delegate_set(obj, index, val);
                }
                VM::push(val); // assignment expressions return the value
                break;
            }

            case OpCode::OP_GET_PROPERTY: {
                uint16_t name_idx = read_short();
                Value obj = pop();

                // inline cache fast path for plain objects (dict_mode objects always take the slow path)
                if (obj.is_object()) {
                    ObjectObj *oobj = static_cast<ObjectObj *>(obj.heap_ptr());
                    auto &ic = prop_ic[(static_cast<unsigned>(name_idx)) & PROP_IC_MASK];
#ifndef DISABLE_JIT
                    // resolve the field slot for the trace recorder while obj is live
                    if (trace_was_recording) {
                        trace_prop_recordable = false;
                        if (!oobj->dict_mode) {
                            const uint32_t sit = oobj->shape->slot_of(field_id_for_name(name_idx));
                            if (sit != ObjectShape::NoSlot && sit < oobj->fields.size()) {
                                trace_prop_slot = static_cast<uint32_t>(sit);
                                trace_prop_recordable = true;
                            }
                        }
                    }
#endif
                    if (!oobj->dict_mode && ic.shape == oobj->shape && ic.name_idx == name_idx && ic.slot < oobj->fields.size()) {
                        VM::push(*oobj->materialize_lazy_field(ic.slot)); // IC hit
                    } else {
                        Value *v = oobj->get_field_by_id(field_id_for_name(name_idx));
                        if (v) {
                            if (!oobj->dict_mode) {
                                const uint32_t sit = oobj->shape->slot_of(field_id_for_name(name_idx));
                                if (sit != ObjectShape::NoSlot) {
                                    ic.shape = oobj->shape;
                                    ic.name_idx = name_idx;
                                    ic.slot = sit;
                                }
                            }
                            VM::push(*v);
                        } else {
                            VM::push(Value::none());
                        }
                    }
                } else if (obj.is_class_instance()) {
                    const std::string &name = chunk->strings[name_idx];
                    const auto &instance = obj.get_class_instance();
                    // check private field access
                    if (instance->layout && instance->layout->private_fields.count(name) && current_class_name != instance->class_name) {
                        bytecode_runtime_fatal("Cannot access private field '" + name + "' of class '" + instance->class_name + "'!", "");
                        has_error = true;
                        return false;
                    }
                    const Value *fv = instance->get_field(name);
                    VM::push(fv ? *fv : Value::none());
                } else if (obj.is_function()) {
                    const Value *v = obj.get_function().get_property(chunk->strings[name_idx]);
                    VM::push(v ? *v : Value::none());
                } else if (obj.is_delegate()) {
                    // Delegate get trap. After the object fast path so prop-IC is untouched.
                    VM::push(runtime->delegate_get(obj, Value::make_string(chunk->strings[name_idx])));
                } else {
                    const std::string &name = chunk->strings[name_idx];
                    if (obj.is_array() && name == "length") {
                        VM::push(Value::make_int(static_cast<int64_t>(obj.get_array().size())));
                    } else if (obj.is_bytes() && name == "length") {
                        VM::push(Value::make_int(static_cast<int64_t>(obj.get_bytes().size())));
                    } else if (obj.is_string() && name == "length") {
                        VM::push(Value::make_int(static_cast<int64_t>(obj.get_string().size())));
                    } else if (obj.is_handle()) {
                        Value out_val;
                        switch (eval_handle_member(runtime_ptr(), obj, name, out_val, [&] { runtime->process_completed_io(); })) {
                            case HandleMemberResult::Ok:
                                VM::push(std::move(out_val));
                                break;
                            case HandleMemberResult::Shutdown:
                                return false;
                            case HandleMemberResult::Throw:
                                if (!dispatch_throw(out_val)) {
                                    return false;
                                }
                                break;
                            case HandleMemberResult::Fatal:
                                bytecode_runtime_fatal(
                                    "Unknown handle member '" + name + "' (valid: await, ready, failed, error, status_code, duration)", name
                                );
                                has_error = true;
                                return false;
                        }
                    } else if (obj.is_string()) {
                        std::string class_name = obj.get_string();
                        const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
                        if (class_decl) {
                            ensure_static_fields_inited(class_name, class_decl);
                            std::string key = class_name + "." + name;
                            auto &sf = Parser::get_static_fields();
                            auto it = sf.find(key);
                            if (it != sf.end()) {
                                VM::push(it->second);
                            } else {
                                VM::push(Value::none());
                            }
                        } else {
                            // Not a class name, treat like other non-object types
                            if (starts_with(name, "__")) {
                                VM::push(Value::none());
                            } else {
                                bytecode_runtime_fatal("Cannot access property '" + name + "' on string value", name);
                                has_error = true;
                                return false;
                            }
                        }
                    } else {
                        // Compiler-internal properties (__variant, __data) are used as
                        // speculative probes in match/pattern expressions, silently return none for non-objects.
                        //
                        // For all other properties, this is a fatal user error.
                        if (starts_with(name, "__")) {
                            VM::push(Value::none());
                        } else {
                            bytecode_runtime_fatal("Cannot access property '" + name + "' on " + (obj.is_none() ? "null" : "non-object") + " value", name);
                            has_error = true;
                            return false;
                        }
                    }
                }
                break;
            }

            case OpCode::OP_CLOSE_UPVALUES: {
                uint16_t first_slot = read_short();
                current_frame().close_upvalues_from(first_slot);
                break;
            }

            case OpCode::OP_SET_PROPERTY: {
                uint16_t name_idx = read_short();
                Value val = pop();
                Value obj = pop();

                if (obj.is_object()) {
                    ObjectObj *oobj = static_cast<ObjectObj *>(obj.heap_ptr());
                    auto &ic = prop_ic[(static_cast<unsigned>(name_idx)) & PROP_IC_MASK];
#ifndef DISABLE_JIT
                    // resolve the field slot for the trace recorder while obj is live
                    if (trace_was_recording) {
                        trace_prop_recordable = false;
                        if (!oobj->dict_mode && !oobj->frozen) {
                            const uint32_t sit = oobj->shape->slot_of(field_id_for_name(name_idx));
                            if (sit != ObjectShape::NoSlot && sit < oobj->fields.size()) {
                                trace_prop_slot = static_cast<uint32_t>(sit);
                                trace_prop_recordable = true;
                            }
                        }
                    }
#endif
                    if (!oobj->dict_mode && !oobj->frozen && ic.shape == oobj->shape && ic.name_idx == name_idx && ic.slot < oobj->fields.size()) {
                        oobj->clear_lazy_field(ic.slot);
                        oobj->fields[ic.slot] = val; // IC hit, direct write
                    } else {
                        oobj->set_field_by_id(field_id_for_name(name_idx), val);
                        if (!oobj->dict_mode) {
                            const uint32_t sit = oobj->shape->slot_of(field_id_for_name(name_idx));
                            if (sit != ObjectShape::NoSlot) {
                                ic.shape = oobj->shape;
                                ic.name_idx = name_idx;
                                ic.slot = sit;
                            }
                        }
                    }
                } else if (obj.is_class_instance()) {
                    const std::string &name = chunk->strings[name_idx];
                    auto instance = obj.get_class_instance();
                    if (instance->layout && instance->layout->private_fields.count(name) && current_class_name != instance->class_name) {
                        bytecode_runtime_fatal("Cannot access private field '" + name + "' of class '" + instance->class_name + "'!", "");
                        has_error = true;
                        return false;
                    }
                    Value *fv = instance->get_field(name);
                    if (fv) {
                        *fv = val;
                    }
                } else if (obj.is_function()) {
                    obj.get_function().set_property(chunk->strings[name_idx], val);
                } else if (obj.is_string()) {
                    std::string cname = obj.get_string();
                    if (const nari::ClassDecl *class_decl = Parser::get_registered_class(cname)) {
                        ensure_static_fields_inited(cname, class_decl);
                        const std::string &name = chunk->strings[name_idx];
                        std::string key = cname + "." + name;
                        Parser::get_static_fields()[key] = val;
                    }
                } else if (obj.is_delegate()) {
                    // Delegate set trap
                    runtime->delegate_set(obj, Value::make_string(chunk->strings[name_idx]), val);
                }
                VM::push(val);
                break;
            }

            // for-each iteration support
            case OpCode::OP_MAKE_ITERATOR: {
                // top of stack has the iterable (array or object)
                // push an iterator: [array_or_keys, index=0] on stack
                Value iterable = pop();
                VM::push(normalize_iterable_to_array(iterable, has_error));
                VM::push(Value::make_int(0));
                break;
            }

            case OpCode::OP_ITER_ARRAY: {
                Value iterable = pop();
                VM::push(normalize_iterable_to_array(iterable, has_error));
                break;
            }

            case OpCode::OP_MAKE_ITERATOR_KV:
                VM::push(build_kv_pairs(pop(), has_error));
                VM::push(Value::make_int(0));
                break;

            case OpCode::OP_ITER_NEXT: {
                // stack has: [..., array, index]
                Value idx_val = pop(); // current index
                Value arr_val = pop(); // the array
                int64_t idx = idx_val.get_int();
                auto &arr = arr_val.get_array();
                if (idx < static_cast<int64_t>(arr.size())) {
                    // push iterator state back for next iteration
                    VM::push(arr_val);                  // array
                    VM::push(Value::make_int(idx + 1)); // next index
                    // push current element value and true
                    VM::push(arr[idx]);               // value
                    VM::push(Value::make_bool(true)); // still iterating
                } else {
                    // done iterating, push iterator back (cleaned up by OP_POP)
                    VM::push(arr_val);                 // array
                    VM::push(Value::make_int(idx));    // index (unchanged)
                    VM::push(Value::make_bool(false)); // done
                }
                break;
            }

            case OpCode::OP_ITER_NEXT_KV: {
                // key-value iteration: stack has [..., pairs_array, index]
                // pairs_array is [[key0, val0], [key1, val1], ...]
                // Pushes: pairs_array, index+1, key, value, true, or pairs_array, index, false
                Value idx_val = pop(); // current index
                Value arr_val = pop(); // the pairs array
                int64_t idx = idx_val.get_int();
                auto &pairs = arr_val.get_array();
                if (idx < static_cast<int64_t>(pairs.size())) {
                    VM::push(arr_val);                  // pairs array
                    VM::push(Value::make_int(idx + 1)); // next index
                    // destructure pair [key, value]
                    const auto &pair = pairs[idx].get_array();
                    VM::push(pair[0]);                // key
                    VM::push(pair[1]);                // value
                    VM::push(Value::make_bool(true)); // still iterating
                } else {
                    VM::push(arr_val);                 // pairs array
                    VM::push(Value::make_int(idx));    // index (unchanged)
                    VM::push(Value::make_bool(false)); // done
                }
                break;
            }

            case OpCode::OP_THROW: {
                Value error = pop();
                const size_t throwing_depth = frames.size();
                bool caught = dispatch_throw(error);
                error = Value::none();
                // Only unwind the JIT caller when the handler is not in the throwing frame
                const bool caught_in_same_frame = caught && frames.size() >= throwing_depth;
                if (!caught_in_same_frame && jit_call_depth > 0) {
                    jit_bail = true;
                }
                if (!caught) {
                    return false;
                }
                break;
            }

            case OpCode::OP_CHECK_TYPE: {
                size_t instr_pc = static_cast<size_t>((ip() - current_function()->code.data())) - 1;
                uint16_t type_str_idx = read_short();
                uint8_t ctx_byte = read_byte(); // 0=param, 1=return, 2=variable
                const Value &val = stack.back();
                const std::string &expected = chunk->strings[type_str_idx];
                RuntimeType expected_type = RuntimeTypeParser(expected).parse();
                if (!runtime_type_matches(runtime_ptr(), val, expected_type)) {
                    Value err = format_type_error(current_function(), chunk, instr_pc, ctx_byte, expected, val);
                    if (!dispatch_throw(err)) {
                        return false;
                    }
                }
                break;
            }

            case OpCode::OP_SETUP_TRY: {
                uint16_t catch_offset = read_short();
                uint16_t finally_offset = read_short();
                TryHandler handler;
                size_t current_pos = ip() - current_function()->code.data();
                // Both offsets are relative to the end of this 5-byte
                // instruction (matching BytecodeVerifier's
                // jump_target_after_operand(operand_pc, 4, rel)).
                handler.catch_ip = current_pos + static_cast<int16_t>(catch_offset);
                handler.finally_ip = current_pos + static_cast<int16_t>(finally_offset);
                handler.stack_depth = stack.size();
                handler.frame_depth = frames.size();
                try_stack.push_back(handler);
                break;
            }

            case OpCode::OP_POP_TRY: {
                if (!try_stack.empty()) {
                    try_stack.pop_back();
                }
                break;
            }

            case OpCode::OP_BEGIN_CATCH: {
                // error value is already on stack (pushed by OP_THROW),
                // nothing extra needed
                break;
            }

            case OpCode::OP_BEGIN_FINALLY: {
                // nothing to do, finally block just runs
                break;
            }

            // class support
            case OpCode::OP_NEW_INSTANCE: {
                uint16_t name_idx = read_short();
                uint8_t argc = read_byte();
                const std::string &class_name = chunk->strings[name_idx];

                // collect args
                std::vector<Value> args;
                args.reserve(argc);
                for (int i = 0; i < argc; i++) {
                    args.push_back(pop());
                }
                std::reverse(args.begin(), args.end());

                VM::push(instantiate_class(class_name, std::move(args)));
                break;
            }

            case OpCode::OP_LOAD_THIS: {
                if (!current_frame().receiver.is_none()) {
                    VM::push(current_frame().receiver);
                } else if (current_instance) {
                    VM::push(Value::from_class_instance(current_instance));
                } else {
                    VM::push(Value::none());
                }
                break;
            }

            case OpCode::OP_CALL_METHOD: {
                uint16_t name_idx = read_short();
                uint8_t argc = read_byte();
                const std::string &method_name = chunk->strings[name_idx];

                // fast path: read obj and args directly from the stack
                // Stack: [..., obj, arg0, arg1, ..., argN-1]  (argN-1 on top)
                const size_t stack_top = stack.size();
                const size_t args_base = stack_top - static_cast<size_t>(argc); // index of arg0
                const size_t obj_idx = args_base - 1;                           // index of obj

                Value &obj_ref = stack[obj_idx]; // peek without popping

                if (obj_ref.is_class_instance()) {
                    // Populate the polymorphic class-method IC during interpreter warmup so
                    // subsequent method-JIT compilation can inline observed leaf methods.
                    uint32_t ic_fidx = UINT32_MAX;
                    bool ic_priv = false;
                    (void)resolve_class_method_ic(obj_ref.get_class_instance(), name_idx, ic_fidx, ic_priv);
                    // class instance: needs args as a vector for the AST-based dispatch.
                    std::vector<Value> args(stack.begin() + args_base, stack.end());
                    Value obj = std::move(stack[obj_idx]);
                    stack.resize(obj_idx);
                    VM::push(call_class_method(obj.get_class_instance(), method_name, std::move(args)));
                    break;
                }

                // Static method call: ClassName.method(args)
                // Gate on there being ANY registered class,
                // otherwise a string receiver is always a plain builtin-method call
                if (obj_ref.is_string() && !Parser::get_all_registered_classes().empty()) {
                    std::string class_name = obj_ref.get_string(); // copy for SSO safety
                    const nari::ClassDecl *class_decl = Parser::get_registered_class(class_name);
                    if (class_decl) {
                        // look for a static method
                        const nari::ClassMethod *found = nullptr;
                        for (const auto &m : class_decl->methods) {
                            if (m.name == method_name && m.is_static) {
                                found = &m;
                                break;
                            }
                        }
                        if (found) {
                            std::vector<Value> args(stack.begin() + args_base, stack.end());
                            stack.resize(obj_idx);
                            // static methods have no 'this'; current_class_name still scopes
                            // static-field and private-member resolution inside the body.
                            Value return_value = Value::none();
                            auto mit = chunk->method_func_idx.find(found);
                            if (mit != chunk->method_func_idx.end()) {
                                ClassContextScope ctx_scope(*this, nullptr, class_name);
                                return_value = call_class_function_sync(mit->second, args.data(), args.size(), nullptr);
                            }
                            VM::push(std::move(return_value));
                            break;
                        }
                        // Check if it's a static field that's callable
                        ensure_static_fields_inited(class_name, class_decl);
                        std::string key = class_name + "." + method_name;
                        auto &sf = Parser::get_static_fields();
                        auto sit = sf.find(key);
                        if (sit != sf.end() && sit->second.is_function()) {
                            std::vector<Value> args(stack.begin() + args_base, stack.end());
                            Value func = sit->second;
                            stack.resize(obj_idx);
                            if (!dispatch_callable_value(func, std::move(args), nullptr, nullptr)) {
                                return false;
                            }
                            break;
                        }
                    }
                }

                if (obj_ref.is_delegate()) {
                    // has_key routes to the `has` trap,
                    // every other method resolves through the get trap then is invoked
                    Value obj = std::move(stack[obj_idx]);
                    if (method_name == "has_key" && argc == 1) {
                        Value key = stack[args_base];
                        bool result = runtime->delegate_has(obj, key);
                        stack.resize(obj_idx);
                        VM::push(Value::make_bool(result));
                    } else {
                        std::vector<Value> args(stack.begin() + args_base, stack.end());
                        stack.resize(obj_idx);
                        VM::push(runtime->delegate_call_method(obj, method_name, std::move(args)));
                    }
                    break;
                }

                if (obj_ref.is_object() || obj_ref.is_function()) {
                    const Value *it_v = nullptr;
                    if (obj_ref.is_object()) {
                        ObjectObj *method_obj = obj_ref.get_obj_ptr();
                        const uint32_t method_slot = method_obj->shape->slot_of(intern_field(method_name));
                        Value lazy_result;
                        if (!method_obj->dict_mode && method_slot != ObjectShape::NoSlot &&
                            method_obj->invoke_lazy_field(method_slot, stack.data() + args_base, argc, lazy_result)) {
                            stack.resize(obj_idx);
                            VM::push(std::move(lazy_result));
                            break;
                        }
                        it_v = method_obj->get_field(method_name);
                    } else {
                        it_v = obj_ref.get_function().get_property(method_name);
                    }
                    if (it_v && it_v->is_function()) {
                        // Object property is a callable, dispatch it.
                        Value obj = obj_ref;
                        Value func = *it_v;
                        std::vector<Value> args(stack.begin() + args_base, stack.end());
                        stack.resize(obj_idx);
                        if (!dispatch_callable_value(func, std::move(args), &obj, &method_name)) {
                            return false;
                        }
                        break;
                    }
                    // Not a callable property, fall through to builtin method dispatch.
                }

                // builtin method call (array, string, object, number, etc.)
                // stack-local buffer avoids heap alloc for argc <= 9.
                {
                    const size_t n = static_cast<size_t>(argc) + 1;
                    Value buf[10];
                    Value *argv;
                    std::vector<Value> overflow;
                    if (n <= 10) {
                        buf[0] = stack[obj_idx];
                        for (size_t i = 0; i < static_cast<size_t>(argc); i++) {
                            buf[i + 1] = stack[args_base + i];
                        }
                        argv = buf;
                    } else {
                        overflow.reserve(n);
                        overflow.push_back(stack[obj_idx]);
                        for (size_t i = 0; i < static_cast<size_t>(argc); i++) {
                            overflow.push_back(stack[args_base + i]);
                        }
                        argv = overflow.data();
                    }
                    stack.resize(obj_idx); // pop obj + args in one shot

                    // IC hit: call the resolved builtin directly.
                    if (name_idx < method_ic_state.size() && method_ic_state[name_idx] == 1) {
                        if (!push_builtin_result(call_builtin_member(method_ic_fn[name_idx], argv, n))) {
                            return false;
                        }
                        break;
                    }

                    // Method names live in the runtime table, not `builtins`.
                    // Extensions live in `builtins` only.
                    ScriptRuntime::BuiltinFn fn = runtime->lookup_method_builtin(method_name);
                    if (fn || builtins.find(method_name) != builtins.end()) {
                        if (fn && name_idx < method_ic_state.size()) {
                            method_ic_fn[name_idx] = fn;
                            method_ic_state[name_idx] = 1;
                        }
                        if (!push_builtin_result(call_builtin(method_name, argv, n))) {
                            return false;
                        }
                    } else {
                        // Uncommon / error path: give a typed diagnostic.
                        std::string type_str = method_receiver_type_name(argv[0]);
                        if (runtime->is_builtin_name(method_name)) {
                            bytecode_runtime_fatal("Method '" + method_name + "' does not exist on type '" + type_str + "'!", "");
                        } else {
                            bytecode_runtime_fatal("'" + method_name + "' is not a method!", "");
                        }
                        has_error = true;
                        return false;
                    }
                }
                break;
            }

            default:
                fprintf(stderr, "unknown opcode: %d\n", static_cast<int>(op));
                has_error = true;
                return false;
        }

#ifndef DISABLE_JIT
        // post-dispatch trace recording hook (already handled inline above for OP_JUMP)
        if (trace_was_recording && !trace_recorder.aborted && op != OpCode::OP_JUMP) {
            trace_record_step(op, insn_base_ptr, insn_pc, trace_func_idx);
        }
#endif

        if (NARI_UNLIKELY(has_error || Runtime::g_runtime_error_occurred.load())) {
            // Native runtime failures are already diagnosed at their source.
            has_error = true;
            return false;
        }
        return true;
    }
}
#endif // NARI_AOT_NO_INTERPRETER

} // namespace bytecode
} // namespace nari

#ifdef NARI_AOT_NO_INTERPRETER
int VM::run_minimal(void (*entry)(VM *)) {
    alignas(CallFrame) unsigned char frame_storage[sizeof(CallFrame)];
    CallFrame *frame = new (frame_storage) CallFrame();
    frames.storage_begin = frame;
    frames.storage_end = frame + 1;
    frames.storage_capacity = frame + 1;
    entry(this);
    return has_error ? 1 : 0;
}

int VM::run_with_recovery(bool retry_on_caught, void (*fn)(void *), void *ctx) {
    std::jmp_buf buf;
    std::jmp_buf *saved_jmp = overflow_jmp;
    overflow_jmp = &buf;
    const GcRootSnapshot saved_gc_roots = snapshot_gc_roots();
    const int jmp_val = setjmp(buf);
    if (jmp_val != 0) {
        jit_call_depth = 0;
        set_jit_captures_raw(nullptr);
        restore_gc_roots(saved_gc_roots);
    }
    if (jmp_val == 0 || (retry_on_caught && jmp_val == 2)) {
        fn(ctx);
    }
    overflow_jmp = saved_jmp;
    return jmp_val;
}
#endif

bool VM::run(Chunk *compiled_chunk) {
    if (!compiled_chunk || compiled_chunk->functions.empty()) {
        return false;
    }

    chunk = compiled_chunk;
#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    // The trace JIT has no chunk identity in its cache key (uses (func_idx, anchor_pc))
    // cached traces also bake absolute bytecode IPs from chunk.functions[i].code.data().
    // Invalidate cached traces before a new run because compiled exits embed bytecode addresses.
    if (jit_session.get()) {
        trace_recorder.reset();
        jit_session.get()->bind_chunk(*chunk);
    }
#endif

#ifdef NARI_AOT_NO_INTERPRETER
    stack.reserve(1024);
    frames.reserve(128);
    // Callbacks route directly through runtime->aot_vm_ctx.
    if (nari_aot_run_stdlib_init) {
        nari_aot_run_stdlib_init(this);
    }
#else
    register_chunk_functions(0);

    // set up FFI callback dispatch so native callbacks can re-enter the VM
    runtime->external_call_function_value = [&](const Value &func_val, const std::vector<Value> &args, const Value *receiver) -> Value {
        return call_function_value_sync(func_val, args, receiver);
    };
    // span form used by the hot delegate-trap path (no vector<Value> creation)
    runtime->fast_call_vm_ctx = this;
    runtime->fast_call_function_value_span = [](void *ctx, const Value &func_val, const Value *args, size_t argc, const Value *receiver) -> Value {
        return static_cast<VM *>(ctx)->call_function_value_span(func_val, args, argc, receiver);
    };
    runtime->external_call_function_value_span = [&](const Value &func_val, const Value *args, size_t argc, const Value *receiver) -> Value {
        return call_function_value_span(func_val, args, argc, receiver);
    };
    runtime->external_global_lookup = [&](const std::string &name) -> Value { return get_global(name); };
#ifndef NARI_BYTECODE_ONLY
    runtime->external_eval_source = [this](const FuncList &funcs, const std::string &entry_name) -> Value { return eval_compile_run(funcs, entry_name); };
#endif

    // Property and method opcodes can run during __stdlib_init__, so their
    // per-string-table caches must exist before entering that function.
    rebuild_global_cache();

    // call __stdlib_init__() if it exists to populate the system object
    uint32_t stdlib_init_idx = 0;
    if (lookup_function_index("__stdlib_init__", stdlib_init_idx)) {
        call_user_function_span(stdlib_init_idx, nullptr, 0, {}, nullptr);
        drain_frames();
    }

    // build indexed global cache now that all globals (builtins + user funcs + __stdlib_init__) are registered
    rebuild_global_cache();
#endif

    // set up main function frame
    FunctionMeta *main_func = &chunk->functions[chunk->main_func_idx];
    frames.emplace_back();
    CallFrame &frame = frames.back();
    frame.function = main_func;
#ifdef NARI_AOT_NO_INTERPRETER
    frame.ip = nullptr;
#else
    frame.ip = main_func->code.data();
#endif
    frame.slot_base = 0;

    // allocate space for local variables
    size_t locals_needed = main_func->num_locals();
    for (size_t i = 0; i < locals_needed; i++) {
        stack.push_back(Value::none());
    }

#if !defined(DISABLE_JIT) && !defined(NARI_AOT_NO_INTERPRETER)
    if (jit_session.get()) {
#ifndef NARI_DISABLE_GDB_JIT
        nari_jit_initial_load_complete();
#endif
    }
#endif

    // Set up longjmp recovery for fatal errors raised from JIT helpers execute instructions until done.
    // In AOT builds the top-level function has a native jit_entry installed by nari_aot_run(), invoke that directly.
    entry_result_set = false; // ignore __stdlib_init__'s return, captured above
#ifdef NARI_AOT_NO_INTERPRETER
    MainEntryRunContext main_ctx{this, main_func, false};
    const int jmp_val = run_with_recovery(true, &run_main_entry, &main_ctx);
#else
    bool aot_entry_called = false;
    const int jmp_val = run_with_recovery(true, [&] {
#ifndef DISABLE_JIT
        if (main_func->jit_entry != nullptr && !aot_entry_called) {
            aot_entry_called = true;
            auto *prev_captures = jit_captures_raw;
            set_jit_captures_raw(nullptr);
            jit_call_depth++;
            main_func->jit_entry(this);
            jit_call_depth--;
            set_jit_captures_raw(prev_captures);
            if (!stack.empty()) {
                entry_result = stack.back();
                entry_result_set = true;
            }
            return;
        }
#endif
        drain_frames();
    });
#endif
    if (jmp_val == 1) {
        return false;
    }
    if (jmp_val == 3) {
        return true;
    }

    // An Err propagated out of top-level code has no caller.
#ifdef NARI_AOT_NO_INTERPRETER
    if (!has_error && entry_result_set && runtime->aot_hooks && runtime->aot_hooks->report_entry_error &&
        runtime->aot_hooks->report_entry_error(*runtime, entry_result)) {
        return false;
    }
#else
    if (!has_error && entry_result_set && report_entry_error(*runtime, entry_result)) {
        return false;
    }
#endif

    // auto-call start() if it exists
    if (!has_error && !Runtime::g_shutdown_requested.load()) {
#ifdef NARI_AOT_NO_INTERPRETER
        if (nari_aot_run_start) {
            StartEntryRunContext start_ctx{this, &nari_aot_run_start, false, 0};
            const int start_jmp_val = run_with_recovery(true, &run_start_entry, &start_ctx);
            if (start_jmp_val == 1) {
                return false;
            }
            if (start_jmp_val == 3) {
                return true;
            }
            if (!has_error && runtime->aot_hooks && runtime->aot_hooks->report_entry_error &&
                runtime->aot_hooks->report_entry_error(*runtime, Value::from_raw(start_ctx.result))) {
                return false;
            }
        }
#else
        uint32_t start_idx = 0;
        if (lookup_function_index("start", start_idx)) {
            bool start_called = false;
            size_t stack_before_start = 0;
            const int start_jmp_val = run_with_recovery(true, [&] {
                entry_result_set = false;
                if (!start_called) {
                    stack_before_start = stack.size();
                    start_called = true;
                    call_user_function_span(start_idx, nullptr, 0, {}, nullptr);
                }
                drain_frames();
            });
            if (start_jmp_val == 1) {
                return false;
            }
            if (start_jmp_val == 3) {
                return true;
            }

            // An Err propagated (or returned) out of start() has no caller
            // either, report it the same way as a top-level propagation.
            if (!has_error) {
                const Value start_result = entry_result_set ? entry_result : (stack.size() > stack_before_start ? stack.back() : Value::none());
                if (report_entry_error(*runtime, start_result)) {
                    return false;
                }
            }
        }
#endif
    }

#ifdef NARI_AOT_NO_INTERPRETER
    if (aot_run_event_loop) {
        aot_run_event_loop(this);
    }
#else
    run_event_loop();
#endif

    return !has_error;
}
