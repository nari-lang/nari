#include "internal.h"

#include "prelude_enums.h"

namespace nari {
namespace type_checker_detail {

bool TypeCheckerImpl::is_object_builtin_method(const std::string &m) {
    static const std::unordered_set<std::string> names = {"keys", "values", "has_key", "entries", "assign", "freeze", "is_frozen"};
    return names.count(m) != 0;
}

bool TypeCheckerImpl::is_string_builtin_method(const std::string &m) {
    static const std::unordered_set<std::string> names = {"substr",        "last_index_of", "split",     "replace",  "replace_all", "trim",
                                                          "trim_start",    "trim_end",      "to_upper",  "to_lower", "starts_with", "ends_with",
                                                          "char_at",       "char_code_at",  "pad_start", "pad_end",  "repeat",      "at",
                                                          "to_char_array", "length",        "includes",  "index_of"};
    return names.count(m) != 0;
}

bool TypeCheckerImpl::is_array_builtin_method(const std::string &m) {
    static const std::unordered_set<std::string> names = {"push",   "pop",  "slice",      "concat",  "join",          "sort",   "map",      "filter",
                                                          "reduce", "find", "find_index", "reverse", "every",         "some",   "for_each", "splice",
                                                          "fill",   "flat", "flat_map",   "at",      "last_index_of", "length", "includes", "index_of"};
    return names.count(m) != 0;
}

bool TypeCheckerImpl::is_bytes_builtin_method(const std::string &m) {
    static const std::unordered_set<std::string> names = {
        "to_array", "pop", "push", "slice", "concat", "fill", "reverse", "includes", "index_of", "at", "length"
    };
    return names.count(m) != 0;
}

bool TypeCheckerImpl::is_regex_builtin_method(const std::string &m) {
    return m == "test" || m == "exec";
}

// Return types for global builtin functions when invoked (also callable
// through method syntax, e.g. `123.to_string()`). Returns nullptr when the
// name is not a recognized builtin return.
TypeAnnotationPtr TypeCheckerImpl::global_builtin_return_type(const std::string &name) const {
    if (is_one_of(name, {"to_string", "typeof", "json_stringify", "__format_value", "from_char_code", "read_line"})) {
        return TypeAnnotation::make_named("string");
    }
    if (name == "to_number" || name == "__js_to_number") {
        return TypeAnnotation::make_named("number");
    }
    if (is_one_of(
            name,
            {"to_bool",
             "is_number",
             "is_string",
             "is_bool",
             "is_array",
             "is_bytes",
             "is_object",
             "is_function",
             "is_delegate",
             "contains",
             "__shutdown_requested"}
        )) {
        return TypeAnnotation::make_named("bool");
    }
    if (is_one_of(name, {"parse_int", "time", "__gc_collect", "__gc_stats", "master"})) {
        return name == "time" ? TypeAnnotation::make_named("float") : TypeAnnotation::make_named("int");
    }
    if (name == "parse_float" || name == "random") {
        return TypeAnnotation::make_named("float");
    }
    if (name == "keys") {
        return TypeAnnotation::make_named("string", true);
    }
    if (name == "range") {
        return TypeAnnotation::make_named("int", true);
    }
    if (name == "bytes") {
        return TypeAnnotation::make_named("bytes");
    }
    if (name == "panic") {
        return TypeAnnotation::make_named("never");
    }
    if (is_one_of(name, {"print", "__write_stdout", "__write_stderr", "assert", "set_timeout", "set_interval", "clear_interval"})) {
        return TypeAnnotation::make_named("void");
    }
    if (is_one_of(name, {"Delegate", "delegate_target", "delegate_handler"})) {
        return TypeAnnotation::make_named("any");
    }
    return nullptr;
}

TypeAnnotationPtr
TypeCheckerImpl::builtin_return_for_single(const TypeAnnotation *resolved, const std::string &member, const std::vector<TypeAnnotationPtr> *arg_types) const {
    auto arr_elem = [&]() -> TypeAnnotationPtr {
        if (auto e = element_type_for(resolved)) {
            return e;
        }
        return TypeAnnotation::make_named("any");
    };
    if (resolved->kind == TypeKind::Tuple || resolved->kind == TypeKind::Array || is_array_like(resolved)) {
        TypeAnnotationPtr elem = arr_elem();
        if (member == "push") {
            return TypeAnnotation::make_named("void");
        }
        if (is_one_of(member, {"pop", "find", "at"})) {
            return elem;
        }
        if (is_one_of(member, {"slice", "concat", "filter", "sort", "reverse", "fill", "splice"})) {
            return TypeAnnotation::make_array(elem ? elem->clone() : TypeAnnotation::make_named("any"));
        }
        if (member == "map") {
            if (arg_types && !arg_types->empty() && (*arg_types)[0] && resolve_type((*arg_types)[0].get())->kind == TypeKind::Function) {
                auto ft = resolve_type((*arg_types)[0].get());
                if (ft->return_type) {
                    return TypeAnnotation::make_array(ft->return_type->clone());
                }
            }
            return TypeAnnotation::make_named("any", true);
        }
        if (member == "reduce") {
            if (arg_types && arg_types->size() >= 2 && (*arg_types)[1]) {
                return (*arg_types)[1]->clone();
            }
            return elem;
        }
        if (is_one_of(member, {"find_index", "length", "index_of", "last_index_of"})) {
            return TypeAnnotation::make_named("int");
        }
        if (is_one_of(member, {"every", "some", "includes"})) {
            return TypeAnnotation::make_named("bool");
        }
        if (member == "join") {
            return TypeAnnotation::make_named("string");
        }
        if (member == "for_each") {
            return TypeAnnotation::make_named("void");
        }
        if (member == "flat" || member == "flat_map") {
            return TypeAnnotation::make_named("any", true);
        }
    }
    if (resolved->kind == TypeKind::Object) {
        if (member == "keys") {
            return TypeAnnotation::make_named("string", true);
        }
        if (member == "values" || member == "entries") {
            return TypeAnnotation::make_named("any", true);
        }
        if (member == "has_key" || member == "is_frozen") {
            return TypeAnnotation::make_named("bool");
        }
        if (member == "assign" || member == "freeze") {
            return resolved->clone();
        }
        if (member == "length") {
            return TypeAnnotation::make_named("int");
        }
        if (member == "includes") {
            return TypeAnnotation::make_named("bool");
        }
        if (member == "index_of") {
            return TypeAnnotation::make_named("int");
        }
    }
    if (resolved->kind == TypeKind::Named) {
        const std::string &name = resolved->name;
        if (name == "string") {
            if (is_one_of(member, {"length", "char_code_at", "index_of", "last_index_of"})) {
                return TypeAnnotation::make_named("int");
            }
            if (member == "split" || member == "to_char_array") {
                return TypeAnnotation::make_named("string", true);
            }
            if (is_one_of(member, {"starts_with", "ends_with", "includes"})) {
                return TypeAnnotation::make_named("bool");
            }
            if (is_one_of(
                    member,
                    {"substr",
                     "replace",
                     "replace_all",
                     "trim",
                     "trim_start",
                     "trim_end",
                     "to_upper",
                     "to_lower",
                     "char_at",
                     "pad_start",
                     "pad_end",
                     "repeat",
                     "at"}
                )) {
                return TypeAnnotation::make_named("string");
            }
        }
        if (name == "bytes") {
            if (member == "to_array") {
                return TypeAnnotation::make_named("int", true);
            }
            if (is_one_of(member, {"pop", "at", "length", "index_of"})) {
                return TypeAnnotation::make_named("int");
            }
            if (member == "push") {
                return TypeAnnotation::make_named("void");
            }
            if (member == "includes") {
                return TypeAnnotation::make_named("bool");
            }
            if (is_one_of(member, {"slice", "concat", "fill", "reverse"})) {
                return TypeAnnotation::make_named("bytes");
            }
        }
        if (name == "regex") {
            if (member == "test") {
                return TypeAnnotation::make_named("bool");
            }
            if (member == "exec") {
                return TypeAnnotation::make_named("object");
            }
        }
        if (name == "handle" || name == "Handle") {
            if (member == "ready" || member == "failed") {
                return TypeAnnotation::make_named("bool");
            }
            if (member == "status_code" || member == "duration") {
                return TypeAnnotation::make_named("int");
            }
            if (member == "await") {
                if (auto inner = handle_element_type(resolved)) {
                    return inner;
                }
                return TypeAnnotation::make_named("any");
            }
            if (member == "error") {
                return TypeAnnotation::make_named("any");
            }
        }
        if (is_one_of(name, {"object", "Object", "Record"})) {
            if (member == "keys") {
                return TypeAnnotation::make_named("string", true);
            }
            if (member == "values" || member == "entries") {
                return TypeAnnotation::make_named("any", true);
            }
            if (is_one_of(member, {"has_key", "is_frozen", "includes"})) {
                return TypeAnnotation::make_named("bool");
            }
            if (member == "length" || member == "index_of") {
                return TypeAnnotation::make_named("int");
            }
            if (member == "assign" || member == "freeze") {
                return TypeAnnotation::make_named("object");
            }
        }
    }
    if (auto g = global_builtin_return_type(member)) {
        return g;
    }
    return nullptr;
}

TypeAnnotationPtr
TypeCheckerImpl::builtin_return_type(const TypeAnnotation *recv_raw, const std::string &member, const std::vector<TypeAnnotationPtr> *arg_types) const {
    auto r = resolve_type(recv_raw);
    if (r->kind == TypeKind::Union) {
        std::vector<TypeAnnotationPtr> parts;
        for (const auto &m : r->union_types) {
            if (is_named_shape(m.get(), "null")) {
                continue;
            }
            auto t = builtin_return_type(m.get(), member, arg_types);
            if (t) {
                parts.push_back(std::move(t));
            }
        }
        return union_of(parts);
    }
    if (auto t = builtin_return_for_single(r.get(), member, arg_types)) {
        return t;
    }
    if (auto g = global_builtin_return_type(member)) {
        return g;
    }
    return TypeAnnotation::make_named("any");
}

MemberLookup TypeCheckerImpl::member_lookup_single(const TypeAnnotation *resolved, const std::string &member, const ASTNode *site, bool for_call) {
    MemberLookup out;
    auto missing = [&](const std::string &type_str) {
        report_node("type '" + type_str + "' has no member '" + member + "'", site);
        out.kind = MemberLookup::Kind::Error;
        return std::move(out);
    };
    auto dynamic_any = [&]() {
        out.kind = MemberLookup::Kind::Dynamic;
        out.type = TypeAnnotation::make_named("any");
        return std::move(out);
    };
    auto builtin = [&]() {
        out.kind = MemberLookup::Kind::Builtin;
        out.type = builtin_return_type(resolved, member, nullptr);
        return std::move(out);
    };
    auto function_any = [&]() {
        auto ft = std::make_unique<TypeAnnotation>();
        ft->kind = TypeKind::Function;
        ft->return_type = TypeAnnotation::make_named("any");
        out.kind = MemberLookup::Kind::Field;
        out.type = std::move(ft);
        return std::move(out);
    };

    if (resolved->kind == TypeKind::Object) {
        for (const auto &f : resolved->object_fields) {
            if (f.name == member && f.type) {
                out.kind = MemberLookup::Kind::Field;
                out.type = f.optional ? TypeAnnotation::make_optional(f.type->clone()) : f.type->clone();
                return out;
            }
        }
        if (is_object_builtin_method(member) || is_one_of(member, {"length", "includes", "index_of"})) {
            return for_call ? builtin() : function_any();
        }
        return missing(resolved->to_string());
    }
    if (resolved->kind == TypeKind::Function) {
        if (is_object_builtin_method(member) || is_array_builtin_method(member) || is_string_builtin_method(member) || global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return dynamic_any();
    }
    if (resolved->kind == TypeKind::Array || resolved->kind == TypeKind::Tuple || is_array_like(resolved)) {
        if (is_array_builtin_method(member)) {
            if (!for_call && member == "length") {
                out.kind = MemberLookup::Kind::Field;
                out.type = TypeAnnotation::make_named("int");
                return out;
            }
            return for_call ? builtin() : function_any();
        }
        if (global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return missing(resolved->to_string());
    }
    if (resolved->kind != TypeKind::Named) {
        return dynamic_any();
    }

    const std::string &name = resolved->name;
    if (name == "any" || is_type_param(name)) {
        return dynamic_any();
    }
    if (name == "unknown") {
        report_node("cannot access member '" + member + "' on value of type 'unknown' (narrow it first)", site);
        out.kind = MemberLookup::Kind::Error;
        return out;
    }
    if (is_one_of(name, {"object", "Object", "Record"})) {
        if (is_object_builtin_method(member) || is_one_of(member, {"length", "includes", "index_of"})) {
            return for_call ? builtin() : (member == "length" ? [&]() {
                MemberLookup m;
                m.kind = MemberLookup::Kind::Field;
                m.type = TypeAnnotation::make_named("int");
                return m;
            }()
                                                              : function_any());
        }
        return dynamic_any();
    }
    if (name == "function") {
        if (is_object_builtin_method(member) || is_array_builtin_method(member) || is_string_builtin_method(member) || global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return dynamic_any();
    }
    if (name == "string") {
        if (member == "length" && !for_call) {
            out.kind = MemberLookup::Kind::Field;
            out.type = TypeAnnotation::make_named("int");
            return out;
        }
        if (is_string_builtin_method(member) || global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return missing("string");
    }
    if (name == "bytes") {
        if (member == "length" && !for_call) {
            out.kind = MemberLookup::Kind::Field;
            out.type = TypeAnnotation::make_named("int");
            return out;
        }
        if (is_bytes_builtin_method(member) || global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return missing("bytes");
    }
    if (name == "regex") {
        if (is_regex_builtin_method(member) || global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return missing("regex");
    }
    if (name == "handle" || name == "Handle") {
        if (is_one_of(member, {"await", "ready", "failed", "error", "status_code", "duration"})) {
            out.kind = MemberLookup::Kind::Field;
            out.type = builtin_return_type(resolved, member, nullptr);
            return out;
        }
        return missing(name == "handle" ? "handle" : resolved->to_string());
    }
    if (classes_.count(name)) {
        auto cf = class_fields_.find(name);
        if (cf != class_fields_.end()) {
            auto fit = cf->second.find(member);
            if (fit != cf->second.end() && fit->second) {
                out.kind = MemberLookup::Kind::Field;
                out.type = substitute_class_member(resolved, fit->second.get());
                return out;
            }
        }
        auto cm = class_methods_.find(name);
        if (cm != class_methods_.end()) {
            auto mit = cm->second.find(member);
            if (mit != cm->second.end()) {
                out.kind = MemberLookup::Kind::ClassMethod;
                auto ft = function_type_from_sig(mit->second);
                out.type = substitute_class_member(resolved, ft.get());
                out.enforce_arity = true;
                return out;
            }
        }
        if (global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        return missing(name);
    }
    if (enums_.count(name)) {
        if (name == "Error" && member == "message") {
            out.kind = MemberLookup::Kind::EnumMethod;
            auto ft = std::make_unique<TypeAnnotation>();
            ft->kind = TypeKind::Function;
            ft->return_type = TypeAnnotation::make_named("string");
            out.type = std::move(ft);
            return out;
        }
        static const std::unordered_set<std::string> variant_methods = {
            "is_ok", "is_err", "expect", "unwrap", "unwrap_or", "unwrap_err", "map", "map_err", "and_then", "or_else", "is_some", "is_none", "filter"
        };
        if (variant_methods.count(member)) {
            out.kind = MemberLookup::Kind::EnumMethod;
            if (is_one_of(member, {"is_ok", "is_err", "is_some", "is_none"})) {
                out.type = TypeAnnotation::make_named("bool");
            } else {
                out.type = TypeAnnotation::make_named("any");
            }
            return out;
        }
        if (global_builtin_return_type(member)) {
            return for_call ? builtin() : function_any();
        }
        if (name == "Result" || name == "Option") {
            return dynamic_any();
        }
        return missing(name);
    }
    if (is_one_of(name, {"Promise", "error"}) || prelude_enums::has_enum(name) || starts_with(name, "__builtin_")) {
        return dynamic_any();
    }
    // Unknown/external named type (e.g. FFI handle registered at runtime):
    // keep dynamic rather than rejecting valid imported values.
    return dynamic_any();
}

MemberLookup
TypeCheckerImpl::member_lookup(const TypeAnnotation *obj_raw, const std::string &member, const ASTNode *site, bool for_call, bool optional_access) {
    auto resolved = resolve_type(obj_raw);
    if (resolved->kind != TypeKind::Union) {
        if (is_named_shape(resolved.get(), "null")) {
            if (optional_access) {
                MemberLookup out;
                out.kind = MemberLookup::Kind::OptionalNull;
                out.type = TypeAnnotation::make_named("null");
                return out;
            }
            report_node("cannot access member '" + member + "' on null", site);
            MemberLookup out;
            out.kind = MemberLookup::Kind::Error;
            return out;
        }
        return member_lookup_single(resolved.get(), member, site, for_call);
    }

    bool has_null = false;
    std::vector<const TypeAnnotation *> non_null;
    for (const auto &m : resolved->union_types) {
        if (!m) {
            continue;
        }
        if (is_named_shape(m.get(), "null")) {
            has_null = true;
            continue;
        }
        non_null.push_back(m.get());
    }
    if (non_null.empty()) {
        if (optional_access) {
            MemberLookup out;
            out.kind = MemberLookup::Kind::OptionalNull;
            out.type = TypeAnnotation::make_named("null");
            return out;
        }
        report_node("cannot access member '" + member + "' on nullable type '" + resolved->to_string() + "'", site);
        MemberLookup out;
        out.kind = MemberLookup::Kind::Error;
        return out;
    }
    if (has_null && !optional_access) {
        report_node("cannot access member '" + member + "' on nullable type '" + resolved->to_string() + "' (check for null first or use ?.)", site);
        MemberLookup out;
        out.kind = MemberLookup::Kind::Error;
        return out;
    }

    // If one union arm is any/type-param, the whole access is dynamic.
    for (const auto *m : non_null) {
        if (has_top_dynamic_member(m)) {
            MemberLookup out;
            out.kind = MemberLookup::Kind::Dynamic;
            out.type = TypeAnnotation::make_named("any");
            out.nullable_result = has_null && optional_access;
            return out;
        }
    }

    MemberLookup merged;
    merged.kind = MemberLookup::Kind::Field;
    merged.enforce_arity = true;
    merged.nullable_result = has_null && optional_access;
    std::vector<TypeAnnotationPtr> parts;
    bool all_dynamic = true;
    bool any_builtin = false;
    for (const auto *m : non_null) {
        auto sub = member_lookup_single(m, member, site, for_call);
        if (sub.kind == MemberLookup::Kind::Error) {
            return sub;
        }
        if (sub.kind != MemberLookup::Kind::Dynamic) {
            all_dynamic = false;
        }
        if (sub.kind == MemberLookup::Kind::Builtin) {
            any_builtin = true;
        }
        if (sub.kind == MemberLookup::Kind::ClassMethod || sub.kind == MemberLookup::Kind::EnumMethod) {
            // keep callable kind
        }
        if (sub.type) {
            parts.push_back(sub.type->clone());
        }
        if (sub.kind == MemberLookup::Kind::Dynamic) {
            merged.kind = MemberLookup::Kind::Dynamic;
        } else if (any_builtin) {
            merged.kind = MemberLookup::Kind::Builtin;
        } else if (merged.kind != MemberLookup::Kind::Dynamic) {
            merged.kind = sub.kind;
        }
        if (!sub.enforce_arity) {
            merged.enforce_arity = false;
        }
    }
    if (all_dynamic) {
        merged.kind = MemberLookup::Kind::Dynamic;
        merged.type = TypeAnnotation::make_named("any");
        return merged;
    }
    if (parts.empty()) {
        merged.type = TypeAnnotation::make_named("any");
    } else {
        merged.type = union_of(parts);
    }
    return merged;
}

TypeAnnotationPtr TypeCheckerImpl::index_access_type(const TypeAnnotation *obj_raw, const Expr *index_expr, const Expr *site, bool optional_access) {
    auto idx_ty = index_expr ? infer_expr(index_expr) : TypeAnnotation::make_named("any");
    auto resolved = resolve_type(obj_raw);
    auto handle_single = [&](const TypeAnnotation *t) -> TypeAnnotationPtr {
        if (t->kind == TypeKind::Object) {
            if (index_expr && index_expr->kind == ExprKind::String) {
                const auto *se = static_cast<const StringExpr *>(index_expr);
                for (const auto &f : t->object_fields) {
                    if (f.name == se->value && f.type) {
                        return f.optional ? TypeAnnotation::make_optional(f.type->clone()) : f.type->clone();
                    }
                }
                report_node("type '" + t->to_string() + "' has no property '" + se->value + "'", site);
                return TypeAnnotation::make_named("any");
            }
            std::vector<TypeAnnotationPtr> parts;
            for (const auto &f : t->object_fields) {
                if (f.type) {
                    parts.push_back(f.optional ? TypeAnnotation::make_optional(f.type->clone()) : f.type->clone());
                }
            }
            return parts.empty() ? TypeAnnotation::make_named("any") : union_of(parts);
        }
        if (t->kind == TypeKind::Tuple) {
            if (index_expr && index_expr->kind == ExprKind::Number) {
                const auto *ne = static_cast<const NumberExpr *>(index_expr);
                if (!ne->is_float) {
                    if (ne->i < 0 || static_cast<size_t>(ne->i) >= t->tuple_types.size()) {
                        report_node("tuple index " + std::to_string(ne->i) + " is out of bounds for tuple type '" + t->to_string() + "'", site);
                        return TypeAnnotation::make_named("any");
                    }
                    return t->tuple_types[static_cast<size_t>(ne->i)] ? t->tuple_types[static_cast<size_t>(ne->i)]->clone() : TypeAnnotation::make_named("any");
                }
            }
            if (idx_ty && (is_named_shape(resolve_type(idx_ty.get()).get(), "string") || is_named_shape(resolve_type(idx_ty.get()).get(), "bool"))) {
                report_node("tuple type '" + t->to_string() + "' must be indexed by an integer", site);
            }
            std::vector<TypeAnnotationPtr> parts;
            for (const auto &tt : t->tuple_types) {
                parts.push_back(tt ? tt->clone() : TypeAnnotation::make_named("any"));
            }
            return parts.empty() ? TypeAnnotation::make_named("any") : union_of(parts);
        }
        if (t->kind == TypeKind::Array) {
            return t->element_type ? t->element_type->clone() : TypeAnnotation::make_named("any");
        }
        if (t->kind == TypeKind::Named) {
            if (t->name == "any" || is_type_param(t->name)) {
                return TypeAnnotation::make_named("any");
            }
            if (t->name == "unknown") {
                report_node("cannot index value of type 'unknown' (narrow it first)", site);
                return TypeAnnotation::make_named("any");
            }
            if (is_one_of(t->name, {"object", "Object", "Record", "function"})) {
                return TypeAnnotation::make_named("any");
            }
            if (auto ae = array_element_type(t)) {
                return ae;
            }
            if (t->name == "string") {
                return TypeAnnotation::make_named("string");
            }
            if (t->name == "bytes") {
                return TypeAnnotation::make_named("int");
            }
            if (t->name == "array" || t->name == "Array") {
                return TypeAnnotation::make_named("any");
            }
        }
        if (t->kind == TypeKind::Function) {
            return TypeAnnotation::make_named("any");
        }
        report_node("cannot index value of type '" + t->to_string() + "'", site);
        return TypeAnnotation::make_named("any");
    };

    if (resolved->kind == TypeKind::Union) {
        bool has_null = false;
        std::vector<const TypeAnnotation *> non_null;
        for (const auto &m : resolved->union_types) {
            if (!m) {
                continue;
            }
            if (is_named_shape(m.get(), "null")) {
                has_null = true;
                continue;
            }
            non_null.push_back(m.get());
        }
        if (non_null.empty()) {
            if (optional_access) {
                return TypeAnnotation::make_named("null");
            }
            report_node("cannot index nullable type '" + resolved->to_string() + "'", site);
            return TypeAnnotation::make_named("any");
        }
        if (has_null && !optional_access) {
            report_node("cannot index nullable type '" + resolved->to_string() + "' (check for null first or use ?.[])", site);
            return TypeAnnotation::make_named("any");
        }
        for (const auto *m : non_null) {
            if (has_top_dynamic_member(m)) {
                return TypeAnnotation::make_named("any");
            }
        }
        std::vector<TypeAnnotationPtr> parts;
        for (const auto *m : non_null) {
            auto part = handle_single(m);
            if (part) {
                parts.push_back(std::move(part));
            }
        }
        TypeAnnotationPtr combined = union_of(parts);
        if (has_null && optional_access) {
            combined = TypeAnnotation::make_optional(std::move(combined));
        }
        return combined;
    }
    if (is_named_shape(resolved.get(), "null")) {
        if (optional_access) {
            return TypeAnnotation::make_named("null");
        }
        report_node("cannot index null", site);
        return TypeAnnotation::make_named("any");
    }
    return handle_single(resolved.get());
}
} // namespace type_checker_detail
} // namespace nari
