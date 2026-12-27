#include "internal.h"

namespace nari {
namespace type_checker_detail {

// Recursively substitute generic type parameters in a type annotation.
TypeAnnotationPtr
TypeCheckerImpl::substitute_type_params(const TypeAnnotation *t, const std::unordered_map<std::string, TypeAnnotationPtr> &subs, int depth) const {
    if (!t) {
        return nullptr;
    }
    if (depth > 24) {
        return t->clone();
    }
    if (t->kind == TypeKind::Named && t->generic_args.empty()) {
        auto it = subs.find(t->name);
        if (it != subs.end() && it->second) {
            auto replacement = it->second->clone();
            if (t->is_array) {
                return TypeAnnotation::make_array(std::move(replacement));
            }
            if (t->fixed_array_count > 0) {
                replacement->fixed_array_count = t->fixed_array_count;
            }
            return replacement;
        }
    }
    auto out = t->clone();
    for (auto &ga : out->generic_args) {
        ga = substitute_type_params(ga.get(), subs, depth + 1);
    }
    if (out->element_type) {
        out->element_type = substitute_type_params(out->element_type.get(), subs, depth + 1);
    }
    for (auto &u : out->union_types) {
        u = substitute_type_params(u.get(), subs, depth + 1);
    }
    for (auto &tt : out->tuple_types) {
        tt = substitute_type_params(tt.get(), subs, depth + 1);
    }
    for (auto &f : out->object_fields) {
        f.type = substitute_type_params(f.type.get(), subs, depth + 1);
    }
    for (auto &fp : out->func_params) {
        fp.type = substitute_type_params(fp.type.get(), subs, depth + 1);
    }
    if (out->return_type) {
        out->return_type = substitute_type_params(out->return_type.get(), subs, depth + 1);
    }
    return out;
}

std::unordered_map<std::string, TypeAnnotationPtr>
TypeCheckerImpl::build_type_param_subs(const std::vector<std::string> &params, const std::vector<TypeAnnotationPtr> &args) const {
    std::unordered_map<std::string, TypeAnnotationPtr> subs;
    for (size_t i = 0; i < params.size(); ++i) {
        if (i < args.size() && args[i]) {
            subs[params[i]] = args[i]->clone();
        } else {
            subs[params[i]] = TypeAnnotation::make_named("any");
        }
    }
    return subs;
}

bool TypeCheckerImpl::is_generic_param_name(const std::vector<std::string> &params, const std::string &name) {
    return std::find(params.begin(), params.end(), name) != params.end();
}

bool TypeCheckerImpl::type_contains_generic_param(const TypeAnnotation *t, const std::vector<std::string> &params) {
    if (!t) {
        return false;
    }
    if (t->kind == TypeKind::Named) {
        if (is_generic_param_name(params, t->name)) {
            return true;
        }
        for (const auto &ga : t->generic_args) {
            if (type_contains_generic_param(ga.get(), params)) {
                return true;
            }
        }
        if (t->is_array || t->fixed_array_count > 0) {
            return false;
        }
    }
    if (t->element_type && type_contains_generic_param(t->element_type.get(), params)) {
        return true;
    }
    for (const auto &u : t->union_types) {
        if (type_contains_generic_param(u.get(), params)) {
            return true;
        }
    }
    for (const auto &tt : t->tuple_types) {
        if (type_contains_generic_param(tt.get(), params)) {
            return true;
        }
    }
    for (const auto &f : t->object_fields) {
        if (type_contains_generic_param(f.type.get(), params)) {
            return true;
        }
    }
    for (const auto &fp : t->func_params) {
        if (type_contains_generic_param(fp.type.get(), params)) {
            return true;
        }
    }
    if (type_contains_generic_param(t->return_type.get(), params)) {
        return true;
    }
    return false;
}

void TypeCheckerImpl::bind_generic_inference(std::unordered_map<std::string, TypeAnnotationPtr> &subs, const std::string &name, const TypeAnnotation *actual)
    const {
    auto it = subs.find(name);
    if (it == subs.end() || !it->second) {
        subs[name] = actual ? actual->clone() : TypeAnnotation::make_named("any");
        return;
    }
    if (is_assignable(actual, it->second.get())) {
        return;
    }
    if (is_assignable(it->second.get(), actual)) {
        it->second = actual ? actual->clone() : TypeAnnotation::make_named("any");
        return;
    }
    it->second = widened_type(it->second.get(), actual);
}

bool TypeCheckerImpl::unify_type_pattern(
    const TypeAnnotation *pattern_raw,
    const TypeAnnotation *actual_raw,
    const std::vector<std::string> &gparams,
    std::unordered_map<std::string, TypeAnnotationPtr> &subs,
    int depth
) const {
    if (!pattern_raw || !actual_raw || depth > 16) {
        return true;
    }
    auto pattern_owned = resolve_type(pattern_raw);
    auto actual_owned = resolve_type(actual_raw);
    const TypeAnnotation *pattern = pattern_owned.get();
    const TypeAnnotation *actual = actual_owned.get();

    if (pattern->kind == TypeKind::Named && is_generic_param_name(gparams, pattern->name)) {
        if (pattern->is_array) {
            if (auto elem = array_element_type(actual)) {
                bind_generic_inference(subs, pattern->name, elem.get());
            } else {
                bind_generic_inference(subs, pattern->name, actual);
            }
            return true;
        }
        if (pattern->fixed_array_count > 0) {
            if (actual->kind == TypeKind::Named) {
                auto elem = actual->clone();
                elem->fixed_array_count = 0;
                elem->is_array = false;
                bind_generic_inference(subs, pattern->name, elem.get());
            } else {
                bind_generic_inference(subs, pattern->name, actual);
            }
            return true;
        }
        bind_generic_inference(subs, pattern->name, actual);
        return true;
    }

    if (pattern->kind == TypeKind::Union) {
        // Prefer concrete union arms (e.g. `null`) before generic arms
        // (e.g. `T` in `T | null`) so narrowing the arm is deterministic.
        std::vector<const TypeAnnotation *> arms;
        for (const auto &m : pattern->union_types) {
            if (m && !type_contains_generic_param(m.get(), gparams)) {
                arms.push_back(m.get());
            }
        }
        for (const auto &m : pattern->union_types) {
            if (m && type_contains_generic_param(m.get(), gparams)) {
                arms.push_back(m.get());
            }
        }
        auto match_one = [&](const TypeAnnotation *act) {
            auto clone_subs = [](const std::unordered_map<std::string, TypeAnnotationPtr> &src) {
                std::unordered_map<std::string, TypeAnnotationPtr> dst;
                for (const auto &kv : src) {
                    if (kv.second) {
                        dst.emplace(kv.first, kv.second->clone());
                    }
                }
                return dst;
            };
            for (const auto *arm : arms) {
                auto trial = clone_subs(subs);
                if (unify_type_pattern(arm, act, gparams, trial, depth + 1)) {
                    subs = std::move(trial);
                    return true;
                }
            }
            return false;
        };
        if (actual->kind == TypeKind::Union) {
            for (const auto &am : actual->union_types) {
                if (!match_one(am.get())) {
                    return false;
                }
            }
            return true;
        }
        return match_one(actual);
    }

    if (pattern->kind == TypeKind::Array) {
        if (actual->kind == TypeKind::Tuple) {
            for (const auto &te : actual->tuple_types) {
                if (!unify_type_pattern(pattern->element_type.get(), te.get(), gparams, subs, depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        if (auto elem = array_element_type(actual)) {
            return unify_type_pattern(pattern->element_type.get(), elem.get(), gparams, subs, depth + 1);
        }
        return false;
    }

    if (pattern->kind == TypeKind::Tuple) {
        if (actual->kind == TypeKind::Tuple) {
            if (actual->tuple_types.size() != pattern->tuple_types.size()) {
                return false;
            }
            for (size_t i = 0; i < pattern->tuple_types.size(); ++i) {
                if (!unify_type_pattern(pattern->tuple_types[i].get(), actual->tuple_types[i].get(), gparams, subs, depth + 1)) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }

    if (pattern->kind == TypeKind::Object) {
        if (actual->kind != TypeKind::Object) {
            return false;
        }
        for (const auto &pf : pattern->object_fields) {
            const ObjectTypeField *found = nullptr;
            for (const auto &af : actual->object_fields) {
                if (af.name == pf.name) {
                    found = &af;
                    break;
                }
            }
            if (!found) {
                if (pf.optional) {
                    continue;
                }
                return false;
            }
            if (!unify_type_pattern(pf.type.get(), found->type.get(), gparams, subs, depth + 1)) {
                return false;
            }
        }
        return true;
    }

    if (pattern->kind == TypeKind::Function) {
        if (actual->kind != TypeKind::Function) {
            return false;
        }
        if (pattern->return_type && actual->return_type) {
            if (!unify_type_pattern(pattern->return_type.get(), actual->return_type.get(), gparams, subs, depth + 1)) {
                return false;
            }
        }
        size_t n = std::min(pattern->func_params.size(), actual->func_params.size());
        for (size_t i = 0; i < n; ++i) {
            if (!unify_type_pattern(pattern->func_params[i].type.get(), actual->func_params[i].type.get(), gparams, subs, depth + 1)) {
                return false;
            }
        }
        return true;
    }

    if (pattern->kind == TypeKind::Named && actual->kind == TypeKind::Named) {
        auto extract_base = [](const TypeAnnotation *t) {
            auto c = t->clone();
            c->is_array = false;
            c->fixed_array_count = 0;
            return c;
        };
        auto pb = extract_base(pattern);
        auto ab = extract_base(actual);
        if (pattern->is_array || pattern->fixed_array_count > 0) {
            if (!actual->is_array && actual->fixed_array_count == 0) {
                return false;
            }
        }
        if (normalize_scalar_name(pb->name) != normalize_scalar_name(ab->name) && pb->name != "any" && pb->name != "unknown") {
            return false;
        }
        if (!pattern->generic_args.empty() && !actual->generic_args.empty()) {
            if (pattern->generic_args.size() != actual->generic_args.size()) {
                return false;
            }
            for (size_t i = 0; i < pattern->generic_args.size(); ++i) {
                if (!unify_type_pattern(pattern->generic_args[i].get(), actual->generic_args[i].get(), gparams, subs, depth + 1)) {
                    return false;
                }
            }
        }
        return true;
    }

    return is_assignable(actual, pattern, depth + 1);
}

FuncSig TypeCheckerImpl::substitute_sig(const FuncSig &sig, const std::unordered_map<std::string, TypeAnnotationPtr> &subs) const {
    FuncSig out = sig.clone();
    for (auto &p : out.param_types) {
        p = substitute_type_params(p.get(), subs);
    }
    if (out.rest_type) {
        out.rest_type = substitute_type_params(out.rest_type.get(), subs);
    }
    if (out.return_type) {
        out.return_type = substitute_type_params(out.return_type.get(), subs);
    }
    out.generic_params.clear();
    return out;
}

FuncSig TypeCheckerImpl::instantiate_generic_sig(const FuncSig &sig, const std::vector<TypeAnnotationPtr> &arg_types) const {
    if (sig.generic_params.empty()) {
        return sig.clone();
    }
    std::unordered_map<std::string, TypeAnnotationPtr> subs;
    size_t n = std::min(sig.param_types.size(), arg_types.size());
    for (size_t i = 0; i < n; ++i) {
        unify_type_pattern(sig.param_types[i].get(), arg_types[i].get(), sig.generic_params, subs);
    }
    if (sig.has_rest && sig.rest_type && arg_types.size() > sig.param_types.size()) {
        auto rest_elem = array_element_type(sig.rest_type.get());
        if (rest_elem) {
            for (size_t i = sig.param_types.size(); i < arg_types.size(); ++i) {
                unify_type_pattern(rest_elem.get(), arg_types[i].get(), sig.generic_params, subs);
            }
        }
    }
    for (const auto &gp : sig.generic_params) {
        if (!subs.count(gp) || !subs[gp]) {
            subs[gp] = TypeAnnotation::make_named("any");
        }
    }
    return substitute_sig(sig, subs);
}

std::unordered_map<std::string, TypeAnnotationPtr> TypeCheckerImpl::class_type_subs(const TypeAnnotation *class_ty) const {
    std::unordered_map<std::string, TypeAnnotationPtr> subs;
    if (!class_ty || class_ty->kind != TypeKind::Named) {
        return subs;
    }
    auto cit = classes_.find(class_ty->name);
    if (cit == classes_.end() || !cit->second) {
        return subs;
    }
    return build_type_param_subs(cit->second->generic_params, class_ty->generic_args);
}

TypeAnnotationPtr TypeCheckerImpl::substitute_class_member(const TypeAnnotation *class_ty, const TypeAnnotation *member_ty) const {
    if (!member_ty) {
        return nullptr;
    }
    auto subs = class_type_subs(class_ty);
    if (subs.empty()) {
        return member_ty->clone();
    }
    return substitute_type_params(member_ty, subs);
}

TypeAnnotationPtr TypeCheckerImpl::make_class_self_type(const ClassDecl *cd) const {
    auto t = TypeAnnotation::make_named(cd->name);
    for (const auto &gp : cd->generic_params) {
        auto p = TypeAnnotation::make_named(gp);
        t->generic_params.push_back(gp);
        t->generic_args.push_back(std::move(p));
    }
    return t;
}

TypeAnnotationPtr TypeCheckerImpl::make_parameterized_class_type(
    const std::string &name, const std::vector<std::string> &gparams, const std::unordered_map<std::string, TypeAnnotationPtr> &subs
) const {
    auto t = TypeAnnotation::make_named(name);
    for (const auto &gp : gparams) {
        auto it = subs.find(gp);
        TypeAnnotationPtr arg = (it != subs.end() && it->second) ? it->second->clone() : TypeAnnotation::make_named("any");
        t->generic_params.push_back(arg->to_string());
        t->generic_args.push_back(std::move(arg));
    }
    return t;
}
} // namespace type_checker_detail
} // namespace nari
