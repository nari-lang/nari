#include "internal.h"

#include "prelude_enums.h"

namespace nari {
namespace type_checker_detail {

bool is_primitive_name(const std::string &tp) {
    static const std::unordered_set<std::string> primitive_names = {"int",     "float",   "number", "string", "bool",   "boolean",  "null",  "void",   "any",
                                                                    "unknown", "never",   "array",  "object", "Object", "function", "regex", "handle", "bytes",
                                                                    "ptr",     "pointer", "i8",     "i16",    "i32",    "i64",      "u8",    "u16",    "u32",
                                                                    "u64",     "f32",     "f64",    "usize",  "isize",  "cstr",     "char"};
    return primitive_names.count(tp) != 0;
}

// Normalize FFI integer/float scalar aliases to core numeric types for checking.
std::string normalize_scalar_name(const std::string &tp) {
    if (is_one_of(tp, {"i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "usize", "isize", "char"})) {
        return "int";
    }
    if (is_one_of(tp, {"f32", "f64"})) {
        return "float";
    }
    if (tp == "boolean") {
        return "bool";
    }
    return tp;
}

// Resolve type aliases (with cycle protection) and normalize Array<T> -> T[]
TypeAnnotationPtr TypeCheckerImpl::resolve_type(const TypeAnnotation *t, int depth) const {
    if (!t) {
        return TypeAnnotation::make_named("any");
    }
    if (depth > 16) {
        return t->clone();
    }
    if (t->kind == TypeKind::Named) {
        // Normalize Array<T> -> T[]
        if (t->name == "Array" && !t->is_array && t->fixed_array_count == 0) {
            if (t->generic_args.size() == 1 && t->generic_args[0]) {
                return TypeAnnotation::make_array(resolve_type(t->generic_args[0].get(), depth + 1));
            }
            return TypeAnnotation::make_named("array");
        }
        // Type alias expansion
        auto it = types_.find(t->name);
        if (it != types_.end() && it->second) {
            const TypeDecl *td = it->second;
            if (td->is_alias() && td->alias_target) {
                TypeAnnotationPtr target;
                if (td->generic_params.empty()) {
                    target = resolve_type(td->alias_target.get(), depth + 1);
                } else {
                    auto subs = build_type_param_subs(td->generic_params, t->generic_args);
                    auto instantiated = substitute_type_params(td->alias_target.get(), subs, depth + 1);
                    target = resolve_type(instantiated.get(), depth + 1);
                }
                if (t->is_array) {
                    return TypeAnnotation::make_array(std::move(target));
                }
                return target;
            }
            if (!t->is_array && t->fixed_array_count == 0 && td->kind == TypeDeclKind::Struct) {
                auto obj = std::make_unique<TypeAnnotation>();
                obj->kind = TypeKind::Object;
                auto subs = build_type_param_subs(td->generic_params, t->generic_args);
                for (const auto &f : td->fields) {
                    auto ft = td->generic_params.empty() ? resolve_type(f.type.get(), depth + 1)
                                                         : resolve_type(substitute_type_params(f.type.get(), subs, depth + 1).get(), depth + 1);
                    obj->object_fields.emplace_back(f.name, std::move(ft), f.optional);
                }
                return obj;
            }
        }
    }
    return t->clone();
}

bool TypeCheckerImpl::is_type_param(const std::string &name) const {
    return active_type_params_.count(name) != 0;
}

bool TypeCheckerImpl::is_known_type_name(const std::string &name) const {
    if (name.empty()) {
        return false;
    }
    if (is_primitive_name(name) || is_type_param(name)) {
        return true;
    }
    if (is_one_of(name, {"Array", "Map", "Record", "Promise", "Handle", "error"}) || prelude_enums::has_enum(name)) {
        return true;
    }
    if (starts_with(name, "__builtin_")) {
        return true; // C compiler builtin types referenced by FFI declarations
    }
    return classes_.count(name) > 0 || enums_.count(name) > 0 || types_.count(name) > 0;
}

void TypeCheckerImpl::validate_type_annotation(const TypeAnnotation *t, const std::string &file, int line, int col) {
    if (!t) {
        return;
    }
    switch (t->kind) {
        case TypeKind::Named: {
            if (!is_known_type_name(t->name)) {
                report("unknown type '" + t->name + "'", file, line, col);
            }
            if (t->name == "Handle" && t->generic_args.size() != 1) {
                report("type 'Handle' requires exactly one type argument", file, line, col);
            }
            for (const auto &ga : t->generic_args) {
                validate_type_annotation(ga.get(), file, line, col);
            }
            break;
        }
        case TypeKind::Array:
            validate_type_annotation(t->element_type.get(), file, line, col);
            break;
        case TypeKind::Union:
            for (const auto &m : t->union_types) {
                validate_type_annotation(m.get(), file, line, col);
            }
            break;
        case TypeKind::Tuple:
            for (const auto &m : t->tuple_types) {
                validate_type_annotation(m.get(), file, line, col);
            }
            break;
        case TypeKind::Object:
            for (const auto &f : t->object_fields) {
                validate_type_annotation(f.type.get(), file, line, col);
            }
            break;
        case TypeKind::Function:
            for (const auto &fp : t->func_params) {
                validate_type_annotation(fp.type.get(), file, line, col);
            }
            validate_type_annotation(t->return_type.get(), file, line, col);
            break;
    }
}

void TypeCheckerImpl::validate_type_annotation(const TypeAnnotation *t, const ASTNode *site) {
    if (site) {
        validate_type_annotation(t, site->filename, site->line, site->col);
    } else {
        validate_type_annotation(t, "", 0, 0);
    }
}

void TypeCheckerImpl::validate_registered_type_decls() {
    for (const auto &[name, td] : types_) {
        if (!td) {
            continue;
        }
        auto saved = active_type_params_;
        for (const auto &gp : td->generic_params) {
            active_type_params_.insert(gp);
        }
        if (td->alias_target) {
            validate_type_annotation(td->alias_target.get(), td);
        }
        for (const auto &f : td->fields) {
            validate_type_annotation(f.type.get(), td);
        }
        active_type_params_ = std::move(saved);
    }
    for (const auto &[name, ed] : enums_) {
        if (!ed) {
            continue;
        }
        auto saved = active_type_params_;
        for (const auto &gp : ed->generic_params) {
            active_type_params_.insert(gp);
        }
        for (const auto &v : ed->variants) {
            for (const auto &tf : v.tuple_fields) {
                validate_type_annotation(tf.get(), ed);
            }
            for (const auto &nf : v.named_fields) {
                validate_type_annotation(nf.type.get(), ed);
            }
        }
        active_type_params_ = std::move(saved);
    }
}

bool TypeCheckerImpl::is_subclass(const std::string &child, const std::string &parent) const {
    std::string cur = child;
    int guard = 0;
    while (!cur.empty() && guard++ < 32) {
        if (cur == parent) {
            return true;
        }
        auto it = classes_.find(cur);
        if (it == classes_.end() || !it->second) {
            break;
        }
        cur = it->second->parent_name;
    }
    return false;
}

// Extract element type of T[] / Array<T> / T[N]
TypeAnnotationPtr TypeCheckerImpl::array_element_type(const TypeAnnotation *t) const {
    if (!t) {
        return nullptr;
    }
    if (t->kind == TypeKind::Array) {
        return t->element_type ? t->element_type->clone() : TypeAnnotation::make_named("any");
    }
    if (t->kind == TypeKind::Named) {
        if (t->is_array || t->fixed_array_count > 0) {
            auto elem = t->clone();
            elem->is_array = false;
            elem->fixed_array_count = 0;
            return elem;
        }
        if (t->name == "Array") {
            if (t->generic_args.size() == 1 && t->generic_args[0]) {
                return t->generic_args[0]->clone();
            }
            return TypeAnnotation::make_named("any");
        }
        if (t->name == "array") {
            return TypeAnnotation::make_named("any");
        }
    }
    return nullptr;
}

// Extract the awaited value type of Handle<T> / handle (untyped handle => any).
TypeAnnotationPtr TypeCheckerImpl::handle_element_type(const TypeAnnotation *t) const {
    if (!t) {
        return nullptr;
    }
    auto r = resolve_type(t);
    if (!r || r->kind != TypeKind::Named || r->is_array || r->fixed_array_count > 0) {
        return nullptr;
    }
    if (r->name != "Handle" && r->name != "handle") {
        return nullptr;
    }
    if (!r->generic_args.empty() && r->generic_args[0]) {
        return r->generic_args[0]->clone();
    }
    return TypeAnnotation::make_named("any");
}

bool TypeCheckerImpl::is_array_like(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    if (t->kind == TypeKind::Array || t->kind == TypeKind::Tuple) {
        return true;
    }
    if (t->kind == TypeKind::Named) {
        return t->is_array || t->fixed_array_count > 0 || t->name == "array" || t->name == "Array";
    }
    return false;
}

bool TypeCheckerImpl::is_assignable(const TypeAnnotation *actual_raw, const TypeAnnotation *expected_raw, int depth) const {
    if (!actual_raw || !expected_raw || depth > 16) {
        return true;
    }
    auto actual_u = resolve_type(actual_raw);
    auto expected_u = resolve_type(expected_raw);
    const TypeAnnotation *actual = actual_u.get();
    const TypeAnnotation *expected = expected_u.get();

    // Special top/bottom types
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->fixed_array_count == 0) {
        if (expected->name == "any" || expected->name == "unknown") {
            return true;
        }
        if (is_type_param(expected->name)) {
            if (actual->kind == TypeKind::Named && !actual->is_array && actual->fixed_array_count == 0) {
                if (actual->name == "any" || actual->name == "never") {
                    return true;
                }
                return is_type_param(actual->name) && actual->name == expected->name;
            }
            if (actual->kind == TypeKind::Union) {
                for (const auto &m : actual->union_types) {
                    if (!is_assignable(m.get(), expected, depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
            return false;
        }
    }
    if (actual->kind == TypeKind::Named && !actual->is_array && actual->fixed_array_count == 0) {
        if (actual->name == "any" || actual->name == "never") {
            return true;
        }
        if (is_type_param(actual->name)) {
            return false;
        }
        if (actual->name == "unknown") {
            return expected->kind == TypeKind::Named && !expected->is_array && (expected->name == "unknown" || expected->name == "any");
        }
    }

    // If expected is Union: actual must match at least one member (or if actual is Union, every member of actual must match expected)
    if (actual->kind == TypeKind::Union) {
        for (const auto &m : actual->union_types) {
            if (!is_assignable(m.get(), expected, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (expected->kind == TypeKind::Union) {
        for (const auto &m : expected->union_types) {
            if (is_assignable(actual, m.get(), depth + 1)) {
                return true;
            }
        }
        return false;
    }

    // Handle<T> is a container of its awaited value type. Bare `handle` is
    // treated as an untyped Handle<any> for compatibility.
    auto is_handle_named = [](const TypeAnnotation *t) {
        return t->kind == TypeKind::Named && !t->is_array && t->fixed_array_count == 0 && (t->name == "handle" || t->name == "Handle");
    };
    if (is_handle_named(expected) || is_handle_named(actual)) {
        if (!is_handle_named(expected) || !is_handle_named(actual)) {
            return false;
        }
        if (actual->generic_args.empty() || expected->generic_args.empty()) {
            return true;
        }
        if (!actual->generic_args[0] || !expected->generic_args[0]) {
            return true;
        }
        return is_assignable(actual->generic_args[0].get(), expected->generic_args[0].get(), depth + 1);
    }

    // Expected is 'void': accepts void or null
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->name == "void") {
        return actual->kind == TypeKind::Named && !actual->is_array && (actual->name == "void" || actual->name == "null");
    }
    // Expected is 'null': accepts null or void
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->name == "null") {
        return actual->kind == TypeKind::Named && !actual->is_array && (actual->name == "null" || actual->name == "void");
    }

    // Expected is generic 'array'
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->fixed_array_count == 0 && expected->name == "array") {
        return is_array_like(actual);
    }

    // Expected is generic 'object' or Map<K, V>
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->fixed_array_count == 0 &&
        is_one_of(expected->name, {"object", "Object", "Map", "Record"})) {
        if (actual->kind == TypeKind::Object) {
            return true;
        }
        if (actual->kind == TypeKind::Named && !actual->is_array &&
            (is_one_of(actual->name, {"object", "Object", "Map", "Record"}) || classes_.count(actual->name) || types_.count(actual->name))) {
            return true;
        }
        return false;
    }

    // Expected is generic 'function'
    if (expected->kind == TypeKind::Named && !expected->is_array && expected->fixed_array_count == 0 && expected->name == "function") {
        if (actual->kind == TypeKind::Function) {
            return true;
        }
        return actual->kind == TypeKind::Named && !actual->is_array && actual->name == "function";
    }

    // Array expected (T[] or T[N])
    if (auto exp_elem = array_element_type(expected)) {
        if (actual->kind == TypeKind::Tuple) {
            for (const auto &te : actual->tuple_types) {
                if (!is_assignable(te.get(), exp_elem.get(), depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        if (auto act_elem = array_element_type(actual)) {
            return is_assignable(act_elem.get(), exp_elem.get(), depth + 1);
        }
        return false;
    }

    // Tuple expected
    if (expected->kind == TypeKind::Tuple) {
        if (actual->kind == TypeKind::Tuple) {
            if (actual->tuple_types.size() != expected->tuple_types.size()) {
                return false;
            }
            for (size_t i = 0; i < expected->tuple_types.size(); ++i) {
                if (!is_assignable(actual->tuple_types[i].get(), expected->tuple_types[i].get(), depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        // Generic 'array' can flow into tuple at dynamic boundary? No, reject concrete T[] -> [int, string] unless any[]
        if (auto act_elem = array_element_type(actual)) {
            if (act_elem->kind == TypeKind::Named && act_elem->name == "any") {
                return true;
            }
        }
        return false;
    }

    // Structural Object expected
    if (expected->kind == TypeKind::Object) {
        if (actual->kind == TypeKind::Object) {
            for (const auto &ef : expected->object_fields) {
                const ObjectTypeField *found = nullptr;
                for (const auto &af : actual->object_fields) {
                    if (af.name == ef.name) {
                        found = &af;
                        break;
                    }
                }
                if (!found) {
                    if (ef.optional) {
                        continue;
                    }
                    return false;
                }
                if (!is_assignable(found->type.get(), ef.type.get(), depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        // Generic 'object' or class instance matching structural fields
        if (actual->kind == TypeKind::Named && !actual->is_array) {
            if (actual->name == "object" || actual->name == "Object") {
                return true;
            }
            auto cf_it = class_fields_.find(actual->name);
            if (cf_it != class_fields_.end()) {
                for (const auto &ef : expected->object_fields) {
                    auto fit = cf_it->second.find(ef.name);
                    if (fit == cf_it->second.end()) {
                        if (ef.optional) {
                            continue;
                        }
                        return false;
                    }
                    if (!is_assignable(fit->second.get(), ef.type.get(), depth + 1)) {
                        return false;
                    }
                }
                return true;
            }
        }
        return false;
    }

    // Function type expected
    if (expected->kind == TypeKind::Function) {
        if (actual->kind == TypeKind::Named && !actual->is_array && actual->name == "function") {
            return true;
        }
        if (actual->kind == TypeKind::Function) {
            // Return type check (if expected return is void, any return type is allowed like TS)
            bool exp_void = expected->return_type && expected->return_type->kind == TypeKind::Named && expected->return_type->name == "void";
            if (!exp_void && !is_assignable(actual->return_type.get(), expected->return_type.get(), depth + 1)) {
                return false;
            }
            // Check overlapping parameters (callbacks with fewer params are allowed, like TS)
            size_t n = std::min(actual->func_params.size(), expected->func_params.size());
            for (size_t i = 0; i < n; ++i) {
                if (!is_assignable(expected->func_params[i].type.get(), actual->func_params[i].type.get(), depth + 1) &&
                    !is_assignable(actual->func_params[i].type.get(), expected->func_params[i].type.get(), depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }

    // Named vs Named
    if (actual->kind == TypeKind::Named && expected->kind == TypeKind::Named && !actual->is_array && !expected->is_array) {
        std::string an = normalize_scalar_name(actual->name);
        std::string en = normalize_scalar_name(expected->name);
        if (an == en) {
            // Parameterized types with explicit arguments must agree on
            // their type arguments (Box<int> is not assignable to Box<string>).
            if (!actual->generic_args.empty() && !expected->generic_args.empty()) {
                if (actual->generic_args.size() != expected->generic_args.size()) {
                    return false;
                }
                for (size_t i = 0; i < actual->generic_args.size(); ++i) {
                    if (!is_assignable(actual->generic_args[i].get(), expected->generic_args[i].get(), depth + 1)) {
                        return false;
                    }
                }
            }
            return true;
        }
        // Numeric compatibility: int -> float, int -> number, float -> number
        if (en == "number" && (an == "int" || an == "float")) {
            return true;
        }
        if (en == "float" && an == "int") {
            return true;
        }
        // Class inheritance: Child <: Parent
        if (classes_.count(an) && classes_.count(en) && is_subclass(an, en)) {
            return true;
        }
        // Unknown user type names (e.g. from native modules / external types)
        if (!is_primitive_name(en) && !classes_.count(en) && !enums_.count(en) && !types_.count(en)) {
            return true;
        }
        if (!is_primitive_name(an) && !classes_.count(an) && !enums_.count(an) && !types_.count(an)) {
            return true;
        }
        return false;
    }

    return false;
}

// Join of an inferred variable's current type with a newly assigned type.
// Stays with the more general type when one subsumes the other, otherwise a
// union; `any`/`unknown` on either side absorbs everything.
TypeAnnotationPtr TypeCheckerImpl::widened_type(const TypeAnnotation *current, const TypeAnnotation *added) const {
    if (!current) {
        return added ? added->clone() : TypeAnnotation::make_named("any");
    }
    if (!added) {
        return current->clone();
    }
    auto cur = resolve_type(current);
    auto add = resolve_type(added);
    auto is_top = [](const TypeAnnotation *t) {
        return t && t->kind == TypeKind::Named && !t->is_array && t->fixed_array_count == 0 && (t->name == "any" || t->name == "unknown");
    };
    if (is_top(cur.get()) || is_top(add.get())) {
        return TypeAnnotation::make_named("any");
    }
    if (is_assignable(add.get(), cur.get())) {
        return cur;
    }
    if (is_assignable(cur.get(), add.get())) {
        return add;
    }
    std::vector<TypeAnnotationPtr> parts;
    parts.push_back(std::move(cur));
    parts.push_back(std::move(add));
    return TypeAnnotation::make_union(std::move(parts));
}

NumericInfo TypeCheckerImpl::numeric_info(const TypeAnnotation *t) const {
    NumericInfo info;
    if (!t) {
        info.ok = info.is_any = true;
        return info;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        info.ok = true;
        info.all_int = true;
        for (const auto &m : r->union_types) {
            auto mi = numeric_info(m.get());
            if (!mi.ok) {
                info.ok = false;
                info.all_int = false;
                break;
            }
            if (mi.is_any) {
                info.is_any = true;
            }
            if (!mi.all_int) {
                info.all_int = false;
            }
        }
        return info;
    }
    if (r->kind != TypeKind::Named || r->is_array || r->fixed_array_count > 0) {
        return info;
    }
    if (r->name == "unknown") {
        // `unknown` must be narrowed before arithmetic/operator use.
        return info;
    }
    if (r->name == "any" || is_type_param(r->name)) {
        info.ok = info.is_any = true;
        return info;
    }
    std::string n = normalize_scalar_name(r->name);
    if (n == "int") {
        info.ok = info.all_int = true;
    } else if (n == "float" || n == "number") {
        info.ok = true;
    }
    return info;
}

bool TypeCheckerImpl::has_string_member(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (has_string_member(m.get())) {
                return true;
            }
        }
        return false;
    }
    return r->kind == TypeKind::Named && !r->is_array && r->name == "string";
}

bool TypeCheckerImpl::is_named_shape(const TypeAnnotation *t, const char *name) const {
    return t && t->kind == TypeKind::Named && !t->is_array && t->fixed_array_count == 0 && t->name == name;
}

bool TypeCheckerImpl::contains_unknown(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (contains_unknown(m.get())) {
                return true;
            }
        }
        return false;
    }
    return is_named_shape(r.get(), "unknown");
}

bool TypeCheckerImpl::has_top_dynamic_member(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (has_top_dynamic_member(m.get())) {
                return true;
            }
        }
        return false;
    }
    if (r->kind != TypeKind::Named || r->is_array || r->fixed_array_count > 0) {
        return false;
    }
    return r->name == "any" || is_type_param(r->name);
}

bool TypeCheckerImpl::has_null_type(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (has_null_type(m.get())) {
                return true;
            }
        }
        return false;
    }
    return is_named_shape(r.get(), "null");
}

TypeAnnotationPtr TypeCheckerImpl::union_of(const std::vector<TypeAnnotationPtr> &types) const {
    std::vector<TypeAnnotationPtr> parts;
    for (const auto &t : types) {
        if (t) {
            parts.push_back(t->clone());
        }
    }
    if (parts.empty()) {
        return TypeAnnotation::make_named("any");
    }
    return TypeAnnotation::make_union(std::move(parts));
}

TypeAnnotationPtr TypeCheckerImpl::element_type_for(const TypeAnnotation *t) const {
    if (!t) {
        return nullptr;
    }
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Tuple) {
        if (r->tuple_types.empty()) {
            return TypeAnnotation::make_named("any");
        }
        std::vector<TypeAnnotationPtr> parts;
        for (const auto &tt : r->tuple_types) {
            parts.push_back(tt ? tt->clone() : TypeAnnotation::make_named("any"));
        }
        return TypeAnnotation::make_union(std::move(parts));
    }
    if (auto ae = array_element_type(r.get())) {
        return ae;
    }
    return nullptr;
}

TypeAnnotationPtr TypeCheckerImpl::function_type_from_sig(const FuncSig &sig) const {
    auto ft = std::make_unique<TypeAnnotation>();
    ft->kind = TypeKind::Function;
    for (size_t i = 0; i < sig.param_types.size(); ++i) {
        ft->func_params.emplace_back(
            "",
            sig.param_types[i] ? sig.param_types[i]->clone() : TypeAnnotation::make_named("any"),
            i < sig.param_optional.size() ? sig.param_optional[i] : false,
            false
        );
    }
    if (sig.has_rest && sig.rest_type) {
        ft->func_params.emplace_back("", sig.rest_type->clone(), true, true);
    }
    ft->return_type = sig.return_type ? sig.return_type->clone() : TypeAnnotation::make_named("any");
    return ft;
}
} // namespace type_checker_detail
} // namespace nari
