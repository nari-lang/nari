#include "internal.h"

namespace nari {
namespace type_checker_detail {

TypeAnnotationPtr TypeCheckerImpl::infer_construction(
    const std::string &class_name, const std::vector<ExprPtr> &args, bool has_spread, const ASTNode *site, const TypeAnnotation *expected_ctx
) {
    const ClassDecl *cd = nullptr;
    auto cit = classes_.find(class_name);
    if (cit != classes_.end()) {
        cd = cit->second;
    }
    std::vector<std::string> gparams = (cd && !cd->generic_params.empty()) ? cd->generic_params : std::vector<std::string>{};

    const FuncSig *init_sig = nullptr;
    auto cm_it = class_methods_.find(class_name);
    if (cm_it != class_methods_.end()) {
        auto init_it = cm_it->second.find("init");
        if (init_it != cm_it->second.end()) {
            init_sig = &init_it->second;
        }
    }

    if (gparams.empty()) {
        if (init_sig) {
            check_call_args(class_name + ".init", *init_sig, args, has_spread, site);
        } else {
            for (const auto &a : args) {
                infer_expr(a.get());
            }
        }
        return TypeAnnotation::make_named(class_name);
    }

    std::vector<TypeAnnotationPtr> arg_types;
    for (size_t i = 0; i < args.size(); ++i) {
        const TypeAnnotation *exp = (init_sig && i < init_sig->param_types.size()) ? init_sig->param_types[i].get() : nullptr;
        arg_types.push_back(infer_expr(args[i].get(), exp));
    }

    std::unordered_map<std::string, TypeAnnotationPtr> subs;
    if (init_sig) {
        size_t n = std::min(init_sig->param_types.size(), arg_types.size());
        for (size_t i = 0; i < n; ++i) {
            unify_type_pattern(init_sig->param_types[i].get(), arg_types[i].get(), gparams, subs);
        }
        if (init_sig->has_rest && init_sig->rest_type && arg_types.size() > init_sig->param_types.size()) {
            auto rest_elem = array_element_type(init_sig->rest_type.get());
            if (rest_elem) {
                for (size_t i = init_sig->param_types.size(); i < arg_types.size(); ++i) {
                    unify_type_pattern(rest_elem.get(), arg_types[i].get(), gparams, subs);
                }
            }
        }
    }

    // Fill any unbound class type parameters from the expected annotation
    // (e.g. `let m: Map<string, int> = new Map()`), otherwise fall back to any.
    auto exp_res = resolve_type(expected_ctx);
    const TypeAnnotation *exp_cls = (exp_res && exp_res->kind == TypeKind::Named && exp_res->name == class_name) ? exp_res.get() : nullptr;
    for (size_t i = 0; i < gparams.size(); ++i) {
        const auto &gp = gparams[i];
        auto it = subs.find(gp);
        if (it == subs.end() || !it->second) {
            if (exp_cls && i < exp_cls->generic_args.size() && exp_cls->generic_args[i]) {
                subs[gp] = exp_cls->generic_args[i]->clone();
            } else {
                subs[gp] = TypeAnnotation::make_named("any");
            }
        }
    }

    if (init_sig) {
        FuncSig inst = substitute_sig(*init_sig, subs);
        check_call_args(class_name + ".init", inst, args, has_spread, site, true, &arg_types);
    }
    return make_parameterized_class_type(class_name, gparams, subs);
}

bool TypeCheckerImpl::validate_enum_variant_path(const std::string &enum_name, const std::string &variant_name, const ASTNode *site) {
    auto it = enums_.find(enum_name);
    if (it == enums_.end() || !it->second) {
        report_node("unknown enum '" + enum_name + "'", site);
        return false;
    }
    for (const auto &variant : it->second->variants) {
        if (variant.name == variant_name) {
            return true;
        }
    }
    report_node("enum '" + enum_name + "' has no variant '" + variant_name + "'", site);
    return false;
}

// Resolve an identifier that refers to an enum variant. Returns nullptr when
// the name is not enum-related at all, so ordinary variables/functions keep
// their existing lookup behavior.
TypeAnnotationPtr TypeCheckerImpl::enum_variant_reference_type(const std::string &name, const ASTNode *site) {
    const size_t sep = name.find("::");
    if (sep != std::string::npos) {
        const std::string enum_name = name.substr(0, sep);
        const std::string variant_name = name.substr(sep + 2);
        if (!validate_enum_variant_path(enum_name, variant_name, site)) {
            return TypeAnnotation::make_named("any");
        }
        return TypeAnnotation::make_named(enum_name);
    }
    if (ambiguous_enum_variants_.count(name)) {
        report_node("enum variant '" + name + "' is ambiguous! Use Enum::Variant", site);
        return TypeAnnotation::make_named("any");
    }
    auto it = enum_variant_to_enum_.find(name);
    if (it != enum_variant_to_enum_.end()) {
        return TypeAnnotation::make_named(it->second);
    }
    return nullptr;
}

TypeAnnotationPtr TypeCheckerImpl::infer_expr(const Expr *expr, const TypeAnnotation *expected_ctx) {
    if (!expr) {
        return TypeAnnotation::make_named("any");
    }
    switch (expr->kind) {
        case ExprKind::Number: {
            const auto *ne = static_cast<const NumberExpr *>(expr);
            return TypeAnnotation::make_named(ne->is_float ? "float" : "int");
        }
        case ExprKind::String:
        case ExprKind::StringInterpolation:
            if (expr->kind == ExprKind::StringInterpolation) {
                const auto *si = static_cast<const StringInterpolationExpr *>(expr);
                for (const auto &p : si->exprs) {
                    if (p) {
                        infer_expr(p.get());
                    }
                }
            }
            return TypeAnnotation::make_named("string");

        case ExprKind::Bool:
            return TypeAnnotation::make_named("bool");

        case ExprKind::Null:
            return TypeAnnotation::make_named("null");

        case ExprKind::Regex:
            return TypeAnnotation::make_named("regex");

        case ExprKind::This:
            return current_class_name_.empty() ? TypeAnnotation::make_named("any") : TypeAnnotation::make_named(current_class_name_);

        case ExprKind::Ident: {
            const auto *id = static_cast<const IdentExpr *>(expr);
            if (const TypeAnnotation *vt = lookup_var(id->name)) {
                return vt->clone();
            }
            auto fit = func_sigs_.find(id->name);
            if (fit != func_sigs_.end()) {
                auto ft = std::make_unique<TypeAnnotation>();
                ft->kind = TypeKind::Function;
                for (size_t i = 0; i < fit->second.param_types.size(); ++i) {
                    ft->func_params.emplace_back("", fit->second.param_types[i]->clone(), fit->second.param_optional[i], false);
                }
                ft->return_type = fit->second.return_type ? fit->second.return_type->clone() : TypeAnnotation::make_named("any");
                return ft;
            }
            if (auto enum_type = enum_variant_reference_type(id->name, expr)) {
                return enum_type;
            }
            return TypeAnnotation::make_named("any");
        }

        case ExprKind::Unary: {
            const auto *u = static_cast<const UnaryExpr *>(expr);
            auto ot = infer_expr(u->operand.get());
            if (u->op == "!") {
                return TypeAnnotation::make_named("bool");
            }
            if (u->op == "~") {
                auto ni = numeric_info(ot.get());
                if (!ni.ok || (!ni.all_int && !ni.is_any)) {
                    report_node("operator '~' cannot be applied to type '" + ot->to_string() + "'", u);
                }
                return TypeAnnotation::make_named("int");
            }
            if (u->op == "-" || u->op == "+") {
                auto ni = numeric_info(ot.get());
                if (!ni.ok) {
                    report_node("operator '" + u->op + "' cannot be applied to type '" + ot->to_string() + "'", u);
                    return TypeAnnotation::make_named("number");
                }
                if (ni.ok && ni.all_int && !ni.is_any) {
                    return TypeAnnotation::make_named("int");
                }
                if (ni.ok && !ni.is_any) {
                    return TypeAnnotation::make_named("number");
                }
                if (ni.is_any) {
                    return TypeAnnotation::make_named("any");
                }
                return TypeAnnotation::make_named("number");
            }
            return TypeAnnotation::make_named("any");
        }

        case ExprKind::Binary: {
            const auto *b = static_cast<const BinaryExpr *>(expr);
            const std::string &op = b->op;
            auto lt = infer_expr(b->left.get());
            TypeAnnotationPtr rt;
            if (op == "&&" || op == "||") {
                // Short-circuit narrowing: `x != null && x.foo` and
                // `x == null || x.foo` check the right operand with the
                // condition established by the left operand.
                push_scope();
                apply_condition_narrowing(b->left.get(), op == "&&");
                rt = infer_expr(b->right.get());
                pop_scope();
            } else {
                rt = infer_expr(b->right.get());
            }
            if (is_one_of(op, {"==", "!=", "===", "!==", "<", "<=", ">", ">="})) {
                return TypeAnnotation::make_named("bool");
            }
            if (op == "&&" || op == "||") {
                if (lt->to_string() == rt->to_string()) {
                    return lt;
                }
                std::vector<TypeAnnotationPtr> u;
                u.push_back(std::move(lt));
                u.push_back(std::move(rt));
                return TypeAnnotation::make_union(std::move(u));
            }
            if (op == "??") {
                auto non_null_l = strip_null(lt.get());
                if (non_null_l->to_string() == rt->to_string()) {
                    return non_null_l;
                }
                std::vector<TypeAnnotationPtr> u;
                u.push_back(std::move(non_null_l));
                u.push_back(std::move(rt));
                return TypeAnnotation::make_union(std::move(u));
            }
            if (is_one_of(op, {"&", "|", "^", "<<", ">>"})) {
                auto ln = numeric_info(lt.get());
                auto rn = numeric_info(rt.get());
                if (!ln.ok) {
                    report_node("operator '" + op + "' cannot be applied to type '" + lt->to_string() + "'", b);
                }
                if (!rn.ok) {
                    report_node("operator '" + op + "' cannot be applied to type '" + rt->to_string() + "'", b);
                }
                return TypeAnnotation::make_named("int");
            }
            if (op == "+") {
                if (contains_unknown(lt.get()) || contains_unknown(rt.get())) {
                    report_node("operator '+' cannot be applied to type 'unknown' (narrow it first)", b);
                    return TypeAnnotation::make_named("any");
                }
                auto arms = [this](const TypeAnnotationPtr &t) {
                    std::vector<TypeAnnotationPtr> out;
                    auto r = resolve_type(t.get());
                    if (r->kind == TypeKind::Union) {
                        for (const auto &m : r->union_types) {
                            if (m) {
                                out.push_back(m->clone());
                            }
                        }
                    } else {
                        out.push_back(std::move(r));
                    }
                    return out;
                };
                auto la = arms(lt);
                auto ra = arms(rt);
                std::vector<TypeAnnotationPtr> outcomes;
                bool invalid = false;
                std::string bad_type;
                for (const auto &l : la) {
                    for (const auto &r : ra) {
                        auto lr = resolve_type(l.get());
                        auto rr = resolve_type(r.get());
                        bool l_str = is_named_shape(lr.get(), "string");
                        bool r_str = is_named_shape(rr.get(), "string");
                        if (l_str || r_str) {
                            outcomes.push_back(TypeAnnotation::make_named("string"));
                            continue;
                        }
                        if (has_top_dynamic_member(lr.get()) || has_top_dynamic_member(rr.get())) {
                            outcomes.push_back(TypeAnnotation::make_named("any"));
                            continue;
                        }
                        if (is_named_shape(lr.get(), "bytes") && is_named_shape(rr.get(), "bytes")) {
                            outcomes.push_back(TypeAnnotation::make_named("bytes"));
                            continue;
                        }
                        auto li = numeric_info(lr.get());
                        auto ri = numeric_info(rr.get());
                        if (li.ok && ri.ok) {
                            if (li.all_int && ri.all_int) {
                                outcomes.push_back(TypeAnnotation::make_named("int"));
                            } else {
                                outcomes.push_back(TypeAnnotation::make_named("float"));
                            }
                            continue;
                        }
                        invalid = true;
                        bad_type = (li.ok ? rr : lr)->to_string();
                        break;
                    }
                    if (invalid) {
                        break;
                    }
                }
                if (invalid) {
                    report_node("operator '+' cannot be applied to type '" + bad_type + "'", b);
                    return TypeAnnotation::make_named("any");
                }
                // Flatten/dedupe outcomes.
                std::vector<TypeAnnotationPtr> unique;
                for (auto &o : outcomes) {
                    if (!o) {
                        continue;
                    }
                    bool seen = false;
                    for (const auto &u : unique) {
                        if (u && u->to_string() == o->to_string()) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) {
                        unique.push_back(o->clone());
                    }
                }
                if (unique.empty()) {
                    return TypeAnnotation::make_named("any");
                }
                if (unique.size() == 1) {
                    return std::move(unique[0]);
                }
                return TypeAnnotation::make_union(std::move(unique));
            }
            if (is_one_of(op, {"-", "*", "/", "%", "**"})) {
                auto ln = numeric_info(lt.get());
                auto rn = numeric_info(rt.get());
                if (!ln.ok) {
                    report_node("operator '" + op + "' cannot be applied to type '" + lt->to_string() + "'", b);
                }
                if (!rn.ok) {
                    report_node("operator '" + op + "' cannot be applied to type '" + rt->to_string() + "'", b);
                }
                if (op == "/") {
                    return TypeAnnotation::make_named("float");
                }
                if (ln.all_int && rn.all_int && !ln.is_any && !rn.is_any) {
                    return TypeAnnotation::make_named("int");
                }
                if (ln.ok && rn.ok && !ln.is_any && !rn.is_any) {
                    return TypeAnnotation::make_named("float");
                }
                if (ln.is_any || rn.is_any) {
                    return TypeAnnotation::make_named("any");
                }
                return TypeAnnotation::make_named("number");
            }
            return TypeAnnotation::make_named("any");
        }

        case ExprKind::Ternary: {
            const auto *t = static_cast<const TernaryExpr *>(expr);
            if (t->condition) {
                infer_expr(t->condition.get());
            }
            push_scope();
            apply_condition_narrowing(t->condition.get(), true);
            auto tt = infer_expr(t->true_expr.get(), expected_ctx);
            pop_scope();
            push_scope();
            apply_condition_narrowing(t->condition.get(), false);
            auto ft = infer_expr(t->false_expr.get(), expected_ctx);
            pop_scope();
            if (tt->to_string() == ft->to_string()) {
                return tt;
            }
            std::vector<TypeAnnotationPtr> u;
            u.push_back(std::move(tt));
            u.push_back(std::move(ft));
            return TypeAnnotation::make_union(std::move(u));
        }

        case ExprKind::ArrayLiteral: {
            const auto *al = static_cast<const ArrayLiteralExpr *>(expr);
            if (al->elements.empty()) {
                return TypeAnnotation::make_named("never", true);
            }
            // If expected context is a Tuple, infer tuple type directly
            if (expected_ctx) {
                auto rctx = resolve_type(expected_ctx);
                if (rctx->kind == TypeKind::Tuple && !al->has_spread) {
                    auto tup = std::make_unique<TypeAnnotation>();
                    tup->kind = TypeKind::Tuple;
                    for (size_t i = 0; i < al->elements.size(); ++i) {
                        const TypeAnnotation *ectx = (i < rctx->tuple_types.size()) ? rctx->tuple_types[i].get() : nullptr;
                        tup->tuple_types.push_back(infer_expr(al->elements[i].get(), ectx));
                    }
                    return tup;
                }
            }
            std::vector<TypeAnnotationPtr> elem_types;
            bool all_same = true;
            std::string first_str;
            for (const auto &el : al->elements) {
                if (el && el->kind == ExprKind::Spread) {
                    const auto *sp = static_cast<const SpreadExpr *>(el.get());
                    auto st = infer_expr(sp->operand.get());
                    if (auto ae = array_element_type(st.get())) {
                        elem_types.push_back(std::move(ae));
                    } else {
                        elem_types.push_back(TypeAnnotation::make_named("any"));
                    }
                } else {
                    elem_types.push_back(infer_expr(el.get()));
                }
                std::string s = elem_types.back()->to_string();
                if (first_str.empty()) {
                    first_str = s;
                } else if (s != first_str) {
                    all_same = false;
                }
            }
            if (all_same) {
                return TypeAnnotation::make_array(std::move(elem_types[0]));
            }
            if (!al->has_spread) {
                // Mixed literal without spread: represent as Tuple so it's assignable to BOTH [T1, T2] and (T1 | T2)[]!
                auto tup = std::make_unique<TypeAnnotation>();
                tup->kind = TypeKind::Tuple;
                tup->tuple_types = std::move(elem_types);
                return tup;
            }
            return TypeAnnotation::make_array(TypeAnnotation::make_union(std::move(elem_types)));
        }

        case ExprKind::ObjectLiteral: {
            const auto *ol = static_cast<const ObjectLiteralExpr *>(expr);
            auto obj = std::make_unique<TypeAnnotation>();
            obj->kind = TypeKind::Object;
            bool has_spread = false;
            for (const auto &entry : ol->entries) {
                if (entry.first.empty()) {
                    has_spread = true;
                    infer_expr(entry.second.get());
                    continue;
                }
                auto vt = infer_expr(entry.second.get());
                if (is_named_shape(resolve_type(vt.get()).get(), "null")) {
                    vt = TypeAnnotation::make_named("any");
                }
                obj->object_fields.emplace_back(entry.first, std::move(vt), false);
            }
            if (has_spread) {
                return TypeAnnotation::make_named("object");
            }
            return obj;
        }

        case ExprKind::Function: {
            const auto *fe = static_cast<const FunctionExpr *>(expr);
            for (const auto &p : fe->params) {
                if (p.type) {
                    validate_type_annotation(p.type.get(), fe);
                }
            }
            if (fe->return_type) {
                validate_type_annotation(fe->return_type.get(), fe);
            }
            auto ctx_fn = (expected_ctx && resolve_type(expected_ctx)->kind == TypeKind::Function) ? resolve_type(expected_ctx) : nullptr;
            auto ft = std::make_unique<TypeAnnotation>();
            ft->kind = TypeKind::Function;
            push_scope();
            for (size_t i = 0; i < fe->params.size(); ++i) {
                const auto &p = fe->params[i];
                TypeAnnotationPtr pt;
                if (p.type) {
                    pt = p.type->clone();
                } else if (ctx_fn && i < ctx_fn->func_params.size() && ctx_fn->func_params[i].type) {
                    pt = ctx_fn->func_params[i].type->clone();
                } else {
                    pt = TypeAnnotation::make_named("any");
                }
                ft->func_params.emplace_back(p.name, pt->clone(), p.is_optional || p.default_value != nullptr, p.is_rest);
                bind_var(p.name, std::move(pt), p.type != nullptr);
            }
            const TypeAnnotation *saved_ret = this->current_return_type;
            auto *saved_spawn_returns = this->current_spawn_return_types_;
            this->current_spawn_return_types_ = nullptr;
            this->current_return_type = fe->return_type.get();
            if (fe->body) {
                check_block_no_scope(fe->body.get());
                if (fe->return_type && !fe->body->stmts.empty() && !fallthrough_return_ok(fe->return_type.get()) && !block_definitely_returns(fe->body.get())) {
                    report_node("function may reach the end without returning a value of type '" + fe->return_type->to_string() + "'", fe);
                }
            }
            this->current_return_type = saved_ret;
            this->current_spawn_return_types_ = saved_spawn_returns;
            pop_scope();
            ft->return_type = fe->return_type ? fe->return_type->clone() : TypeAnnotation::make_named("any");
            return ft;
        }

        case ExprKind::New: {
            const auto *ne = static_cast<const NewExpr *>(expr);
            return infer_construction(ne->class_name, ne->args, false, ne, expected_ctx);
        }

        case ExprKind::Call: {
            const auto *call = static_cast<const CallExpr *>(expr);
            if (!call->type_args.empty() && !(call->callee && call->callee->kind == ExprKind::Member)) {
                report_node("Explicit type arguments are currently only supported on JSON.parse<T>(s)", call);
            }
            if (call->callee && call->callee->kind == ExprKind::Ident) {
                const auto *id = static_cast<const IdentExpr *>(call->callee.get());
                // Direct named function call
                auto fit = func_sigs_.find(id->name);
                if (fit != func_sigs_.end() && !lookup_var(id->name)) {
                    if (!fit->second.generic_params.empty()) {
                        std::vector<TypeAnnotationPtr> arg_types;
                        for (const auto &a : call->args) {
                            arg_types.push_back(infer_expr(a.get()));
                        }
                        FuncSig inst = instantiate_generic_sig(fit->second, arg_types);
                        check_call_args(id->name, inst, call->args, call->has_spread, call, true, &arg_types);
                        return inst.return_type ? inst.return_type->clone() : TypeAnnotation::make_named("any");
                    }
                    check_call_args(id->name, fit->second, call->args, call->has_spread, call);
                    return fit->second.return_type ? fit->second.return_type->clone() : TypeAnnotation::make_named("any");
                }
                // Class constructor called without `new` (e.g. `Counter()`, `Map()`).
                if (classes_.count(id->name)) {
                    return infer_construction(id->name, call->args, call->has_spread, call, expected_ctx);
                }
                // Enum variant constructor call / scoped enum value
                if (!lookup_var(id->name)) {
                    if (auto enum_type = enum_variant_reference_type(id->name, call)) {
                        for (const auto &a : call->args) {
                            infer_expr(a.get());
                        }
                        return enum_type;
                    }
                }
                // Builtin functions
                if (auto g = global_builtin_return_type(id->name)) {
                    for (const auto &a : call->args) {
                        infer_expr(a.get());
                    }
                    return g;
                }
            }

            // Method call: obj.method(args)
            if (call->callee && call->callee->kind == ExprKind::Member) {
                const auto *mem = static_cast<const MemberExpr *>(call->callee.get());
                auto obj_ty = infer_expr(mem->object.get());
                auto lookup = member_lookup(obj_ty.get(), mem->member, mem, true, mem->optional || call->optional);
                TypeAnnotationPtr result;
                if (lookup.kind == MemberLookup::Kind::Error) {
                    for (const auto &a : call->args) {
                        infer_expr(a.get());
                    }
                    return TypeAnnotation::make_named("any");
                }
                if (lookup.type) {
                    auto lr = resolve_type(lookup.type.get());
                    if (lr->kind == TypeKind::Function) {
                        FuncSig sig;
                        for (const auto &fp : lr->func_params) {
                            if (fp.is_rest) {
                                sig.has_rest = true;
                                sig.rest_type = fp.type ? fp.type->clone() : TypeAnnotation::make_named("any");
                            } else {
                                sig.param_types.push_back(fp.type ? fp.type->clone() : TypeAnnotation::make_named("any"));
                                sig.param_optional.push_back(fp.optional);
                                if (!fp.optional) {
                                    sig.min_args = sig.param_types.size();
                                }
                            }
                        }
                        sig.return_type = lr->return_type ? lr->return_type->clone() : TypeAnnotation::make_named("any");
                        std::string cname =
                            (lookup.kind == MemberLookup::Kind::ClassMethod) ? (resolve_type(obj_ty.get())->name + "." + mem->member) : mem->member;
                        check_call_args(cname, sig, call->args, call->has_spread, call, lookup.enforce_arity);
                        result = sig.return_type ? sig.return_type->clone() : TypeAnnotation::make_named("any");
                    }
                }
                if (!result) {
                    std::vector<TypeAnnotationPtr> arg_types;
                    for (const auto &a : call->args) {
                        arg_types.push_back(infer_expr(a.get()));
                    }
                    // `obj.assign({...})` mutates an inferred structural
                    // object; merge source fields into its binding shape.
                    if (mem->member == "assign" && mem->object && mem->object->kind == ExprKind::Ident) {
                        const auto *oid = static_cast<const IdentExpr *>(mem->object.get());
                        if (VarBinding *binding = lookup_binding_mut(oid->name)) {
                            if (binding->type && !binding->explicit_type && binding->type->kind == TypeKind::Object) {
                                for (const auto &at : arg_types) {
                                    auto ar = resolve_type(at.get());
                                    if (!ar || ar->kind != TypeKind::Object) {
                                        continue;
                                    }
                                    for (const auto &f : ar->object_fields) {
                                        if (!f.type) {
                                            continue;
                                        }
                                        ObjectTypeField *existing = nullptr;
                                        for (auto &ef : binding->type->object_fields) {
                                            if (ef.name == f.name) {
                                                existing = &ef;
                                                break;
                                            }
                                        }
                                        if (existing) {
                                            existing->type = widened_type(existing->type.get(), f.type.get());
                                        } else {
                                            binding->type->object_fields.emplace_back(f.name, f.type->clone(), f.optional);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (lookup.kind == MemberLookup::Kind::Builtin || lookup.kind == MemberLookup::Kind::Dynamic) {
                        result = lookup.kind == MemberLookup::Kind::Builtin ? builtin_return_type(obj_ty.get(), mem->member, &arg_types)
                                                                            : TypeAnnotation::make_named("any");
                    } else if (lookup.kind == MemberLookup::Kind::EnumMethod) {
                        result = TypeAnnotation::make_named("any");
                    } else if (lookup.kind == MemberLookup::Kind::Field && lookup.type) {
                        auto lr = resolve_type(lookup.type.get());
                        bool dyn = has_top_dynamic_member(lr.get()) || (lr->kind == TypeKind::Named && is_one_of(lr->name, {"object", "Object", "Record"}));
                        if (!dyn) {
                            report_node("member '" + mem->member + "' of type '" + lookup.type->to_string() + "' is not callable", call);
                        }
                        result = TypeAnnotation::make_named("any");
                    } else {
                        result = TypeAnnotation::make_named("any");
                    }
                }
                if (!call->type_args.empty()) {
                    const bool is_json_parse = (mem->member == "parse" && mem->object &&
                                                mem->object->kind == ExprKind::Ident &&
                                                static_cast<const IdentExpr *>(mem->object.get())->name == "JSON");
                    if (is_json_parse && call->type_args.size() == 1) {
                        auto resolved_target = resolve_type(call->type_args[0].get());
                        auto res_ty = TypeAnnotation::make_named("Result");
                        res_ty->generic_args.push_back(resolved_target ? resolved_target->clone() : call->type_args[0]->clone());
                        res_ty->generic_args.push_back(TypeAnnotation::make_named("Error"));
                        result = std::move(res_ty);
                    } else {
                        report_node("Method '" + mem->member + "' does not accept explicit type arguments", call);
                    }
                }
                if ((mem->optional || call->optional) && result && !has_null_type(result.get())) {
                    result = TypeAnnotation::make_optional(std::move(result));
                }
                return result ? std::move(result) : TypeAnnotation::make_named("any");
            }

            if (call->optional && call->callee) {
                auto callee_ty = infer_expr(call->callee.get());
                auto resolved_optional = resolve_type(callee_ty.get());
                // For `fn?.()`, inspect the non-null arms.
                std::vector<const TypeAnnotation *> arms;
                if (resolved_optional->kind == TypeKind::Union) {
                    for (const auto &m : resolved_optional->union_types) {
                        if (m && !is_named_shape(m.get(), "null")) {
                            arms.push_back(m.get());
                        }
                    }
                } else {
                    arms.push_back(resolved_optional.get());
                }
                for (const auto *arm : arms) {
                    if (arm->kind == TypeKind::Function) {
                        FuncSig sig;
                        for (const auto &fp : arm->func_params) {
                            if (fp.is_rest) {
                                sig.has_rest = true;
                                sig.rest_type = fp.type ? fp.type->clone() : TypeAnnotation::make_named("any");
                            } else {
                                sig.param_types.push_back(fp.type ? fp.type->clone() : TypeAnnotation::make_named("any"));
                                sig.param_optional.push_back(fp.optional);
                                if (!fp.optional) {
                                    sig.min_args = sig.param_types.size();
                                }
                            }
                        }
                        sig.return_type = arm->return_type ? arm->return_type->clone() : TypeAnnotation::make_named("any");
                        check_call_args("<function>", sig, call->args, call->has_spread, call, false);
                        auto rt = sig.return_type ? sig.return_type->clone() : TypeAnnotation::make_named("any");
                        if (has_null_type(rt.get())) {
                            return rt;
                        }
                        return TypeAnnotation::make_optional(std::move(rt));
                    }
                }
                for (const auto &a : call->args) {
                    infer_expr(a.get());
                }
                return TypeAnnotation::make_named("any");
            }

            auto callee_ty = infer_expr(call->callee.get());
            auto resolved_callee = resolve_type(callee_ty.get());
            if (resolved_callee->kind == TypeKind::Function) {
                FuncSig sig;
                for (const auto &fp : resolved_callee->func_params) {
                    if (fp.is_rest) {
                        sig.has_rest = true;
                        sig.rest_type = fp.type ? fp.type->clone() : TypeAnnotation::make_named("any");
                    } else {
                        sig.param_types.push_back(fp.type ? fp.type->clone() : TypeAnnotation::make_named("any"));
                        sig.param_optional.push_back(fp.optional);
                        if (!fp.optional) {
                            sig.min_args = sig.param_types.size();
                        }
                    }
                }
                sig.return_type = resolved_callee->return_type ? resolved_callee->return_type->clone() : TypeAnnotation::make_named("any");
                check_call_args("<function>", sig, call->args, call->has_spread, call, false);
                return sig.return_type ? sig.return_type->clone() : TypeAnnotation::make_named("any");
            }
            if (!has_top_dynamic_member(resolved_callee.get())) {
                bool dyn_obj = resolved_callee->kind == TypeKind::Named && is_one_of(resolved_callee->name, {"object", "Object", "Record", "function"});
                if (!dyn_obj) {
                    report_node("value of type '" + callee_ty->to_string() + "' is not callable", expr);
                }
            }
            for (const auto &a : call->args) {
                infer_expr(a.get());
            }
            return TypeAnnotation::make_named("any");
        }

        case ExprKind::Member: {
            const auto *mem = static_cast<const MemberExpr *>(expr);
            auto obj_ty = infer_expr(mem->object.get());
            auto lookup = member_lookup(obj_ty.get(), mem->member, mem, false, mem->optional);
            if (lookup.kind == MemberLookup::Kind::Error || !lookup.type) {
                return TypeAnnotation::make_named("any");
            }
            if (mem->optional && !has_null_type(lookup.type.get())) {
                return TypeAnnotation::make_optional(lookup.type->clone());
            }
            return lookup.type->clone();
        }

        case ExprKind::Index: {
            const auto *ix = static_cast<const IndexExpr *>(expr);
            auto obj_ty = infer_expr(ix->object.get());
            auto ty = index_access_type(obj_ty.get(), ix->index.get(), ix, ix->optional);
            if (ix->optional && ty && !has_null_type(ty.get())) {
                return TypeAnnotation::make_optional(std::move(ty));
            }
            return ty ? std::move(ty) : TypeAnnotation::make_named("any");
        }

        case ExprKind::Match: {
            const auto *me = static_cast<const MatchExpr *>(expr);
            if (me->scrutinee) {
                infer_expr(me->scrutinee.get());
            }
            std::vector<TypeAnnotationPtr> arm_types;
            for (const auto &arm : me->arms) {
                push_scope();
                bind_pattern(arm.pattern.get());
                if (arm.body) {
                    arm_types.push_back(infer_expr(arm.body.get(), expected_ctx));
                }
                pop_scope();
            }
            if (arm_types.empty()) {
                return TypeAnnotation::make_named("any");
            }
            return TypeAnnotation::make_union(std::move(arm_types));
        }

        case ExprKind::Spawn: {
            const auto *sp = static_cast<const SpawnExpr *>(expr);
            // A spawn body is its own function: its `return`s (and `?`
            // propagations) are collected into the awaited Handle<T> payload
            // instead of being checked against the enclosing return type.
            const TypeAnnotation *saved_ret = this->current_return_type;
            auto *saved_spawn_returns = this->current_spawn_return_types_;
            std::vector<TypeAnnotationPtr> spawn_returns;
            this->current_return_type = nullptr;
            this->current_spawn_return_types_ = &spawn_returns;
            if (sp->body) {
                check_block(sp->body.get());
            }
            this->current_spawn_return_types_ = saved_spawn_returns;
            this->current_return_type = saved_ret;

            TypeAnnotationPtr awaited = spawn_returns.empty() ? TypeAnnotation::make_named("null") : union_of(spawn_returns);
            if (sp->body && !block_definitely_returns(sp->body.get())) {
                std::vector<TypeAnnotationPtr> with_null;
                with_null.push_back(std::move(awaited));
                with_null.push_back(TypeAnnotation::make_named("null"));
                awaited = union_of(with_null);
            }
            return TypeAnnotation::make_handle(std::move(awaited));
        }

        case ExprKind::Spread: {
            const auto *sp = static_cast<const SpreadExpr *>(expr);
            return infer_expr(sp->operand.get());
        }

        case ExprKind::Other:
            return TypeAnnotation::make_named("any");
    }
    return TypeAnnotation::make_named("any");
}

void TypeCheckerImpl::bind_pattern(const Pattern *pat) {
    if (!pat) {
        return;
    }
    if (pat->pattern_kind == PatternKind::Binding) {
        const auto *bp = static_cast<const BindingPattern *>(pat);
        bind_var(bp->name, TypeAnnotation::make_named("any"));
    } else if (pat->pattern_kind == PatternKind::Variant) {
        const auto *vp = static_cast<const VariantPattern *>(pat);
        if (!vp->enum_name.empty()) {
            validate_enum_variant_path(vp->enum_name, vp->variant_name, pat);
        }
        for (const auto &sub : vp->fields) {
            bind_pattern(sub.get());
        }
        for (const auto &fname : vp->named_bindings) {
            bind_var(fname, TypeAnnotation::make_named("any"));
        }
    }
}

// Arity is enforced for named functions/methods/constructors, whose
// signatures are fully annotated. Function-typed values (lambdas, callbacks)
// follow the language's JS-like call semantics: omitted arguments arrive as
// null and extras are ignored, so only the types of supplied arguments are
// checked statically and the runtime parameter checks police the rest.
void TypeCheckerImpl::check_call_args(
    const std::string &callee_name,
    const FuncSig &sig,
    const std::vector<ExprPtr> &args,
    bool has_spread,
    const ASTNode *site,
    bool enforce_arity,
    const std::vector<TypeAnnotationPtr> *pre_types
) {
    if (enforce_arity && !has_spread) {
        if (args.size() < sig.min_args) {
            report_node(
                "too few arguments in call to '" + callee_name + "': expected at least " + std::to_string(sig.min_args) + ", got " +
                    std::to_string(args.size()),
                site
            );
        }
        if (!sig.has_rest && args.size() > sig.param_types.size()) {
            report_node(
                "too many arguments in call to '" + callee_name + "': expected at most " + std::to_string(sig.param_types.size()) + ", got " +
                    std::to_string(args.size()),
                site
            );
        }
    }
    for (size_t i = 0; i < args.size(); ++i) {
        const TypeAnnotation *expected = (i < sig.param_types.size()) ? sig.param_types[i].get() : nullptr;
        TypeAnnotationPtr rest_elem;
        if (!expected && sig.has_rest && sig.rest_type) {
            rest_elem = array_element_type(sig.rest_type.get());
            if (rest_elem) {
                expected = rest_elem.get();
            }
        }
        auto at = (pre_types && i < pre_types->size() && (*pre_types)[i]) ? (*pre_types)[i]->clone() : infer_expr(args[i].get(), expected);
        if (!has_spread && expected) {
            if (i < sig.param_optional.size() && sig.param_optional[i]) {
                auto opt_exp = TypeAnnotation::make_optional(expected->clone());
                if (!is_assignable(at.get(), opt_exp.get())) {
                    report_node(
                        "argument " + std::to_string(i + 1) + " of '" + callee_name + "': type '" + at->to_string() + "' is not assignable to '" +
                            opt_exp->to_string() + "'",
                        args[i].get()
                    );
                }
            } else if (!is_assignable(at.get(), expected)) {
                report_node(
                    "argument " + std::to_string(i + 1) + " of '" + callee_name + "': type '" + at->to_string() + "' is not assignable to '" +
                        expected->to_string() + "'",
                    args[i].get()
                );
            }
        }
    }
}
} // namespace type_checker_detail
} // namespace nari
