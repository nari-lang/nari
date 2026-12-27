#include "internal.h"

namespace nari {
namespace type_checker_detail {

void TypeCheckerImpl::record_decl_type(const Stmt *stmt, const std::string &name, const TypeAnnotation *type) {
    if (!this->info || !stmt || name.empty() || !type) {
        return;
    }
    this->info->declarations[stmt][name] = type->to_string();
}

// True when a raw (unresolved) type names a declared class/struct/enum or
// a union containing one - i.e. its fields/elements come from a written
// declaration rather than being inferred from an object/array literal.
bool TypeCheckerImpl::type_has_declared_schema(const TypeAnnotation *t) const {
    if (!t) {
        return false;
    }
    if (t->kind == TypeKind::Union) {
        for (const auto &m : t->union_types) {
            if (type_has_declared_schema(m.get())) {
                return true;
            }
        }
        return false;
    }
    if (t->kind != TypeKind::Named || t->is_array || t->fixed_array_count > 0) {
        return false;
    }
    return classes_.count(t->name) != 0 || types_.count(t->name) != 0 || enums_.count(t->name) != 0;
}

// True when a write rooted at this expression targets storage whose type
// came from an explicit annotation / class or struct declaration (as
// opposed to an inferred object or array literal, whose fields widen).
bool TypeCheckerImpl::expr_has_declared_storage(const Expr *expr) const {
    if (!expr) {
        return false;
    }
    switch (expr->kind) {
        case ExprKind::Ident: {
            const auto *id = static_cast<const IdentExpr *>(expr);
            if (lookup_var_explicit(id->name)) {
                return true;
            }
            return type_has_declared_schema(lookup_var(id->name));
        }
        case ExprKind::This:
            return true;
        case ExprKind::Member:
            return expr_has_declared_storage(static_cast<const MemberExpr *>(expr)->object.get());
        case ExprKind::Index:
            return expr_has_declared_storage(static_cast<const IndexExpr *>(expr)->object.get());
        default:
            return false;
    }
}

bool TypeCheckerImpl::stmt_definitely_returns(const Stmt *s) {
    if (!s) {
        return false;
    }
    switch (s->stmt_kind) {
        case StmtKind::Return:
            return true;
        case StmtKind::Expr:
            return is_never_call_expr(static_cast<const ExprStmt *>(s)->expr.get());
        case StmtKind::Block: {
            const auto *b = static_cast<const BlockStmt *>(s);
            for (const auto &st : b->stmts) {
                if (stmt_definitely_returns(st.get())) {
                    return true;
                }
            }
            return false;
        }
        case StmtKind::If: {
            const auto *ifs = static_cast<const IfStmt *>(s);
            return ifs->else_branch && stmt_definitely_returns(ifs->then_branch.get()) && stmt_definitely_returns(ifs->else_branch.get());
        }
        case StmtKind::While: {
            const auto *ws = static_cast<const WhileStmt *>(s);
            // while (true) { ... return ... } with no break leaving the loop.
            if (!ws->cond || ws->cond->kind != ExprKind::Bool || !static_cast<const BoolExpr *>(ws->cond.get())->value) {
                return false;
            }
            return stmt_definitely_returns(ws->body.get()) && !block_has_break(ws->body.get());
        }
        case StmtKind::Switch: {
            const auto *sw = static_cast<const SwitchStmt *>(s);
            if (!sw->default_body || !stmt_definitely_returns(sw->default_body.get())) {
                return false;
            }
            for (const auto &c : sw->cases) {
                if (!c.body || !stmt_definitely_returns(c.body.get())) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

// Like stmt_definitely_returns(), but also counts loop-control statements.
// Used for flow narrowing after `if (x == null) continue;` inside loops;
// it must not be used for the missing-return check.
bool TypeCheckerImpl::stmt_definitely_exits(const Stmt *s) {
    if (!s) {
        return false;
    }
    switch (s->stmt_kind) {
        case StmtKind::Return:
        case StmtKind::Break:
        case StmtKind::Continue:
            return true;
        case StmtKind::Expr:
            return is_never_call_expr(static_cast<const ExprStmt *>(s)->expr.get());
        case StmtKind::Block: {
            const auto *b = static_cast<const BlockStmt *>(s);
            for (const auto &st : b->stmts) {
                if (stmt_definitely_exits(st.get())) {
                    return true;
                }
            }
            return false;
        }
        case StmtKind::If: {
            const auto *ifs = static_cast<const IfStmt *>(s);
            return ifs->else_branch && stmt_definitely_exits(ifs->then_branch.get()) && stmt_definitely_exits(ifs->else_branch.get());
        }
        case StmtKind::While: {
            const auto *ws = static_cast<const WhileStmt *>(s);
            if (!ws->cond || ws->cond->kind != ExprKind::Bool || !static_cast<const BoolExpr *>(ws->cond.get())->value) {
                return false;
            }
            return stmt_definitely_exits(ws->body.get()) && !block_has_break(ws->body.get());
        }
        case StmtKind::Switch: {
            const auto *sw = static_cast<const SwitchStmt *>(s);
            if (!sw->default_body || !stmt_definitely_exits(sw->default_body.get())) {
                return false;
            }
            for (const auto &c : sw->cases) {
                if (!c.body || !stmt_definitely_exits(c.body.get())) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

bool TypeCheckerImpl::block_has_break(const Stmt *s) {
    if (!s) {
        return false;
    }
    switch (s->stmt_kind) {
        case StmtKind::Break:
            return true;
        case StmtKind::Block: {
            const auto *b = static_cast<const BlockStmt *>(s);
            for (const auto &st : b->stmts) {
                if (block_has_break(st.get())) {
                    return true;
                }
            }
            return false;
        }
        case StmtKind::If: {
            const auto *ifs = static_cast<const IfStmt *>(s);
            return block_has_break(ifs->then_branch.get()) || block_has_break(ifs->else_branch.get());
        }
        case StmtKind::Switch: {
            const auto *sw = static_cast<const SwitchStmt *>(s);
            for (const auto &c : sw->cases) {
                if (c.body && block_has_break(c.body.get())) {
                    return true;
                }
            }
            return sw->default_body && block_has_break(sw->default_body.get());
        }
        default:
            return false;
    }
}

bool TypeCheckerImpl::block_definitely_returns(const BlockStmt *b) {
    return b && stmt_definitely_returns(b);
}

// Whether falling off the end (producing null) is acceptable for a return type.
bool TypeCheckerImpl::fallthrough_return_ok(const TypeAnnotation *ret) const {
    if (!ret) {
        return true;
    }
    auto r = resolve_type(ret);
    auto name_is = [](const TypeAnnotation *t, const char *n) {
        return t && t->kind == TypeKind::Named && !t->is_array && t->fixed_array_count == 0 && t->name == n;
    };
    if (name_is(r.get(), "any") || name_is(r.get(), "unknown") || name_is(r.get(), "void") || name_is(r.get(), "never")) {
        return true;
    }
    if (r->kind == TypeKind::Named && is_type_param(r->name)) {
        return true;
    }
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (name_is(m.get(), "null") || name_is(m.get(), "void") || name_is(m.get(), "any") || name_is(m.get(), "unknown")) {
                return true;
            }
        }
    }
    return false;
}

void TypeCheckerImpl::check_block(const BlockStmt *blk) {
    if (!blk) {
        return;
    }
    push_scope();
    check_block_no_scope(blk);
    pop_scope();
}

void TypeCheckerImpl::check_block_no_scope(const BlockStmt *blk) {
    if (!blk) {
        return;
    }
    for (const auto &st : blk->stmts) {
        check_stmt(st.get());
    }
}

// Strip 'null' from a union type (for `x != null` narrowing and `??` operator)
TypeAnnotationPtr TypeCheckerImpl::strip_null(const TypeAnnotation *t) const {
    if (!t) {
        return TypeAnnotation::make_named("any");
    }
    auto res = resolve_type(t);
    if (res->kind == TypeKind::Union) {
        std::vector<TypeAnnotationPtr> kept;
        for (const auto &m : res->union_types) {
            if (m && m->kind == TypeKind::Named && !m->is_array && m->name == "null") {
                continue;
            }
            kept.push_back(m->clone());
        }
        if (kept.empty()) {
            return TypeAnnotation::make_named("never");
        }
        return TypeAnnotation::make_union(std::move(kept));
    }
    return res;
}

TypeAnnotationPtr TypeCheckerImpl::typeof_name_to_type(const std::string &s) {
    if (s == "number") {
        std::vector<TypeAnnotationPtr> parts;
        parts.push_back(TypeAnnotation::make_named("int"));
        parts.push_back(TypeAnnotation::make_named("float"));
        return TypeAnnotation::make_union(std::move(parts));
    }
    if (s == "boolean") {
        return TypeAnnotation::make_named("bool");
    }
    return TypeAnnotation::make_named(s);
}

bool TypeCheckerImpl::is_typeof_call_expr(const Expr *e, const IdentExpr *&arg_ident) {
    if (!e || e->kind != ExprKind::Call) {
        return false;
    }
    const auto *c = static_cast<const CallExpr *>(e);
    if (!c->callee || c->callee->kind != ExprKind::Ident) {
        return false;
    }
    if (static_cast<const IdentExpr *>(c->callee.get())->name != "typeof") {
        return false;
    }
    if (c->args.size() != 1 || !c->args[0] || c->args[0]->kind != ExprKind::Ident) {
        return false;
    }
    arg_ident = static_cast<const IdentExpr *>(c->args[0].get());
    return true;
}

bool TypeCheckerImpl::type_matches_typeof_name(const TypeAnnotation *t, const std::string &name) const {
    auto r = resolve_type(t);
    if (r->kind == TypeKind::Union) {
        for (const auto &m : r->union_types) {
            if (type_matches_typeof_name(m.get(), name)) {
                return true;
            }
        }
        return false;
    }
    if (name == "array") {
        return is_array_like(r.get());
    }
    if (r->kind == TypeKind::Named && !r->is_array) {
        return normalize_scalar_name(r->name) == normalize_scalar_name(name);
    }
    return false;
}

TypeAnnotationPtr TypeCheckerImpl::narrow_to_typeof(const TypeAnnotation *cur, const std::string &name, bool positive) const {
    auto target = typeof_name_to_type(name);
    if (!cur) {
        if (positive) {
            return target;
        }
        return TypeAnnotation::make_named("any");
    }
    auto r = resolve_type(cur);
    if (positive) {
        if (r->kind == TypeKind::Union) {
            std::vector<TypeAnnotationPtr> kept;
            for (const auto &m : r->union_types) {
                if (m && type_matches_typeof_name(m.get(), name)) {
                    kept.push_back(m->clone());
                }
            }
            if (!kept.empty()) {
                return TypeAnnotation::make_union(std::move(kept));
            }
        }
        if (is_named_shape(r.get(), "any") || is_named_shape(r.get(), "unknown") || r->kind == TypeKind::Named) {
            return target;
        }
        return target;
    }
    // Negative: remove matching arms where possible.
    if (r->kind == TypeKind::Union) {
        std::vector<TypeAnnotationPtr> kept;
        for (const auto &m : r->union_types) {
            if (m && type_matches_typeof_name(m.get(), name)) {
                continue;
            }
            kept.push_back(m->clone());
        }
        if (!kept.empty() && kept.size() != r->union_types.size()) {
            return TypeAnnotation::make_union(std::move(kept));
        }
    }
    return r;
}

TypeAnnotationPtr TypeCheckerImpl::narrow_to_literal_type(const TypeAnnotation *cur, const TypeAnnotation *lit, bool positive) const {
    auto target = resolve_type(lit);
    if (!cur) {
        if (positive) {
            return target;
        }
        return TypeAnnotation::make_named("any");
    }
    auto r = resolve_type(cur);
    if (positive) {
        if (r->kind == TypeKind::Union) {
            std::vector<TypeAnnotationPtr> kept;
            for (const auto &m : r->union_types) {
                if (m && is_assignable(m.get(), target.get())) {
                    kept.push_back(m->clone());
                }
            }
            if (!kept.empty()) {
                return TypeAnnotation::make_union(std::move(kept));
            }
        }
        return target;
    }
    if (r->kind == TypeKind::Union) {
        std::vector<TypeAnnotationPtr> kept;
        for (const auto &m : r->union_types) {
            if (m && is_assignable(m.get(), target.get())) {
                continue;
            }
            kept.push_back(m->clone());
        }
        if (!kept.empty() && kept.size() != r->union_types.size()) {
            return TypeAnnotation::make_union(std::move(kept));
        }
    }
    return r;
}

void TypeCheckerImpl::bind_narrowed(const std::string &name, TypeAnnotationPtr narrowed) {
    if (!narrowed) {
        return;
    }
    bool expl = lookup_var_explicit(name);
    bind_var(name, std::move(narrowed), expl);
}

void TypeCheckerImpl::apply_condition_narrowing(const Expr *cond, bool truthy) {
    if (!cond) {
        return;
    }
    if (cond->kind == ExprKind::Unary) {
        const auto *u = static_cast<const UnaryExpr *>(cond);
        if (u->op == "!") {
            apply_condition_narrowing(u->operand.get(), !truthy);
            return;
        }
    }
    if (cond->kind == ExprKind::Binary) {
        const auto *bin = static_cast<const BinaryExpr *>(cond);
        if (bin->op == "&&") {
            if (truthy) {
                apply_condition_narrowing(bin->left.get(), true);
                apply_condition_narrowing(bin->right.get(), true);
            }
            return;
        }
        if (bin->op == "||") {
            if (!truthy) {
                apply_condition_narrowing(bin->left.get(), false);
                apply_condition_narrowing(bin->right.get(), false);
            }
            return;
        }
        bool is_eq = (bin->op == "==" || bin->op == "===");
        bool is_neq = (bin->op == "!=" || bin->op == "!==");
        if (is_eq || is_neq) {
            bool equality_holds = (is_eq && truthy) || (is_neq && !truthy);
            bool equality_fails = (is_neq && truthy) || (is_eq && !truthy);
            const IdentExpr *null_side = nullptr;
            if (bin->left && bin->left->kind == ExprKind::Null) {
                if (bin->right && bin->right->kind == ExprKind::Ident) {
                    null_side = static_cast<const IdentExpr *>(bin->right.get());
                }
            } else if (bin->right && bin->right->kind == ExprKind::Null) {
                if (bin->left && bin->left->kind == ExprKind::Ident) {
                    null_side = static_cast<const IdentExpr *>(bin->left.get());
                }
            }
            if (null_side) {
                const TypeAnnotation *cur = lookup_var(null_side->name);
                if (!cur) {
                    return;
                }
                if (equality_fails) {
                    bind_narrowed(null_side->name, strip_null(cur));
                } else if (equality_holds) {
                    bind_narrowed(null_side->name, TypeAnnotation::make_named("null"));
                }
                return;
            }
            // typeof(x) == "T" / "T" == typeof(x)
            const IdentExpr *typeof_ident = nullptr;
            const StringExpr *str_lit = nullptr;
            if (is_typeof_call_expr(bin->left.get(), typeof_ident) && bin->right && bin->right->kind == ExprKind::String) {
                str_lit = static_cast<const StringExpr *>(bin->right.get());
            } else if (is_typeof_call_expr(bin->right.get(), typeof_ident) && bin->left && bin->left->kind == ExprKind::String) {
                str_lit = static_cast<const StringExpr *>(bin->left.get());
            }
            if (typeof_ident && str_lit) {
                const TypeAnnotation *cur = lookup_var(typeof_ident->name);
                if (!cur) {
                    return;
                }
                bind_narrowed(typeof_ident->name, narrow_to_typeof(cur, str_lit->value, equality_holds));
                return;
            }
            // Literal type comparison (int/float/string/bool)
            auto literal_type_of = [&](const Expr *e) -> TypeAnnotationPtr {
                if (!e) {
                    return nullptr;
                }
                if (e->kind == ExprKind::Number) {
                    const auto *n = static_cast<const NumberExpr *>(e);
                    return TypeAnnotation::make_named(n->is_float ? "float" : "int");
                }
                if (e->kind == ExprKind::String) {
                    return TypeAnnotation::make_named("string");
                }
                if (e->kind == ExprKind::Bool) {
                    return TypeAnnotation::make_named("bool");
                }
                return nullptr;
            };
            const IdentExpr *id_side = nullptr;
            TypeAnnotationPtr lit_ty;
            if (bin->left && bin->left->kind == ExprKind::Ident && bin->right) {
                auto lt = literal_type_of(bin->right.get());
                if (lt) {
                    id_side = static_cast<const IdentExpr *>(bin->left.get());
                    lit_ty = std::move(lt);
                }
            } else if (bin->right && bin->right->kind == ExprKind::Ident && bin->left) {
                auto lt = literal_type_of(bin->left.get());
                if (lt) {
                    id_side = static_cast<const IdentExpr *>(bin->right.get());
                    lit_ty = std::move(lt);
                }
            }
            if (id_side && lit_ty) {
                const TypeAnnotation *cur = lookup_var(id_side->name);
                if (!cur) {
                    return;
                }
                bind_narrowed(id_side->name, narrow_to_literal_type(cur, lit_ty.get(), equality_holds));
                return;
            }
        }
    }
    // Plain truthiness on an identifier: `if (x)` strips null.
    if (truthy && cond->kind == ExprKind::Ident) {
        const auto *id = static_cast<const IdentExpr *>(cond);
        if (const TypeAnnotation *cur = lookup_var(id->name)) {
            if (has_null_type(cur)) {
                bind_narrowed(id->name, strip_null(cur));
            }
        }
    }
}

bool TypeCheckerImpl::is_never_call_expr(const Expr *e) {
    if (!e || e->kind != ExprKind::Call) {
        return false;
    }
    const auto *c = static_cast<const CallExpr *>(e);
    if (c->callee && c->callee->kind == ExprKind::Ident) {
        const auto &n = static_cast<const IdentExpr *>(c->callee.get())->name;
        return is_one_of(n, {"panic", "__panic", "exit", "process_exit"});
    }
    return false;
}

void TypeCheckerImpl::check_stmt(const Stmt *stmt) {
    if (!stmt) {
        return;
    }
    switch (stmt->stmt_kind) {
        case StmtKind::Block:
            check_block(static_cast<const BlockStmt *>(stmt));
            return;

        case StmtKind::Expr: {
            const auto *es = static_cast<const ExprStmt *>(stmt);
            if (es->expr) {
                infer_expr(es->expr.get());
            }
            return;
        }

        case StmtKind::VarDecl: {
            const auto *vd = static_cast<const VarDeclStmt *>(stmt);
            if (vd->destructure_kind == DestructureKind::Array) {
                auto init_ty = vd->initializerExpr ? infer_expr(vd->initializerExpr.get()) : TypeAnnotation::make_named("any");
                for (size_t i = 0; i < vd->array_names.size(); ++i) {
                    TypeAnnotationPtr elem_ty;
                    if (init_ty->kind == TypeKind::Tuple && i < init_ty->tuple_types.size()) {
                        elem_ty = init_ty->tuple_types[i]->clone();
                    } else if (auto ae = array_element_type(init_ty.get())) {
                        elem_ty = std::move(ae);
                    } else {
                        elem_ty = TypeAnnotation::make_named("any");
                    }
                    record_decl_type(vd, vd->array_names[i], elem_ty.get());
                    bind_var(vd->array_names[i], std::move(elem_ty));
                }
                return;
            }
            if (vd->destructure_kind == DestructureKind::Object) {
                auto init_ty = vd->initializerExpr ? infer_expr(vd->initializerExpr.get()) : TypeAnnotation::make_named("any");
                auto resolved = resolve_type(init_ty.get());
                for (const auto &[key, var_name] : vd->object_bindings) {
                    TypeAnnotationPtr fty = TypeAnnotation::make_named("any");
                    if (resolved->kind == TypeKind::Object) {
                        for (const auto &f : resolved->object_fields) {
                            if (f.name == key && f.type) {
                                fty = f.optional ? TypeAnnotation::make_optional(f.type->clone()) : f.type->clone();
                                break;
                            }
                        }
                    }
                    record_decl_type(vd, var_name, fty.get());
                    bind_var(var_name, std::move(fty));
                }
                return;
            }

            // Simple variable declaration
            if (vd->type) {
                validate_type_annotation(vd->type.get(), vd);
            }
            if (!vd->initializerExpr) {
                if (!vd->type) {
                    report_node("uninitialized variable '" + vd->name + "' requires a type annotation (e.g. 'let " + vd->name + ": int')", vd);
                    bind_var(vd->name, TypeAnnotation::make_named("any"));
                } else {
                    record_decl_type(vd, vd->name, vd->type.get());
                    bind_var(vd->name, vd->type->clone(), true);
                }
                return;
            }

            // Bind early if initializer is a recursive function expression
            if (vd->type) {
                bind_var(vd->name, vd->type->clone(), true);
            }
            auto init_ty = infer_expr(vd->initializerExpr.get(), vd->type.get());
            if (vd->type) {
                if (!is_assignable(init_ty.get(), vd->type.get())) {
                    report_node(
                        "cannot assign value of type '" + init_ty->to_string() + "' to variable '" + vd->name + "' of type '" + vd->type->to_string() + "'", vd
                    );
                }
                record_decl_type(vd, vd->name, vd->type.get());
                bind_var(vd->name, vd->type->clone(), true);
            } else {
                // Widen empty array literal `[]` (never[]) to any[] and empty `{}` to object when inferred without annotation
                if (init_ty->kind == TypeKind::Named && init_ty->is_array && init_ty->name == "never") {
                    init_ty = TypeAnnotation::make_named("any", true);
                } else if (init_ty->kind == TypeKind::Object && init_ty->object_fields.empty()) {
                    init_ty = TypeAnnotation::make_named("object");
                } else if (init_ty->kind == TypeKind::Named && init_ty->name == "null") {
                    // `let x = null` without annotation is almost always reassigned later; keep as any unless annotated
                    init_ty = TypeAnnotation::make_named("any");
                }
                record_decl_type(vd, vd->name, init_ty.get());
                bind_var(vd->name, std::move(init_ty));
            }
            return;
        }

        case StmtKind::Assign: {
            const auto *as = static_cast<const AssignStmt *>(stmt);
            VarBinding *binding = lookup_binding_mut(as->target);
            const TypeAnnotation *target_ty = binding ? binding->type.get() : lookup_var(as->target);
            auto val_ty = infer_expr(as->value.get(), target_ty);
            if (binding && !binding->explicit_type) {
                // Inferred variable: widen its type to the join instead of erroring.
                binding->type = widened_type(binding->type.get(), val_ty.get());
            } else if (target_ty && !is_assignable(val_ty.get(), target_ty)) {
                report_node(
                    "cannot assign value of type '" + val_ty->to_string() + "' to variable '" + as->target + "' of type '" + target_ty->to_string() + "'", as
                );
            }
            if (binding && binding->explicit_type && binding->type) {
                as->runtime_check_type = binding->type->clone();
            }
            return;
        }

        case StmtKind::IndexAssign: {
            const auto *ia = static_cast<const IndexAssignStmt *>(stmt);
            // Member assignment through a chain rooted at a plain identifier
            // holding an inferred structural object (`root.a.b.d = x`):
            // widen the final field type (e.g. `next: null` later linked to a
            // real node) instead of erroring. Explicitly annotated variables
            // and class instances fall through to the strict check below.
            if (ia->target && ia->target->kind == ExprKind::Member) {
                std::vector<std::string> path;
                const Expr *cursor = ia->target.get();
                bool chain_ok = true;
                while (cursor && cursor->kind == ExprKind::Member) {
                    const auto *m = static_cast<const MemberExpr *>(cursor);
                    path.push_back(m->member);
                    cursor = m->object.get();
                }
                if (chain_ok && cursor && cursor->kind == ExprKind::Ident && !path.empty()) {
                    std::reverse(path.begin(), path.end());
                    const auto *oid = static_cast<const IdentExpr *>(cursor);
                    if (VarBinding *binding = lookup_binding_mut(oid->name)) {
                        if (binding->type && binding->type->kind == TypeKind::Object && !binding->explicit_type) {
                            TypeAnnotation *node = binding->type.get();
                            bool walked = true;
                            for (size_t i = 0; i + 1 < path.size() && walked; ++i) {
                                if (node->kind != TypeKind::Object) {
                                    walked = false;
                                    break;
                                }
                                ObjectTypeField *f = nullptr;
                                for (auto &cand : node->object_fields) {
                                    if (cand.name == path[i]) {
                                        f = &cand;
                                        break;
                                    }
                                }
                                if (!f || !f->type) {
                                    walked = false;
                                    break;
                                }
                                node = f->type.get();
                            }
                            if (walked && node->kind == TypeKind::Object) {
                                auto rhs_ty = infer_expr(ia->value.get());
                                ObjectTypeField *field = nullptr;
                                for (auto &f : node->object_fields) {
                                    if (f.name == path.back()) {
                                        field = &f;
                                        break;
                                    }
                                }
                                if (field) {
                                    field->type = widened_type(field->type.get(), rhs_ty.get());
                                    field->optional = false;
                                } else {
                                    node->object_fields.emplace_back(path.back(), std::move(rhs_ty), false);
                                }
                                return;
                            }
                        }
                    }
                }
            }
            // Index assignment into an inferred array variable: widen the
            // element type likewise.
            if (ia->target && ia->target->kind == ExprKind::Index) {
                const auto *ix = static_cast<const IndexExpr *>(ia->target.get());
                if (ix->object && ix->object->kind == ExprKind::Ident) {
                    const auto *oid = static_cast<const IdentExpr *>(ix->object.get());
                    if (VarBinding *binding = lookup_binding_mut(oid->name)) {
                        if (binding->type && !binding->explicit_type) {
                            if (auto elem = array_element_type(binding->type.get())) {
                                auto rhs_ty = infer_expr(ia->value.get(), elem.get());
                                if (ix->index) {
                                    infer_expr(ix->index.get());
                                }
                                binding->type = TypeAnnotation::make_array(widened_type(elem.get(), rhs_ty.get()));
                                return;
                            }
                            // Dynamic string-keyed writes into an inferred
                            // structural object can add arbitrary keys.
                            if (resolve_type(binding->type.get())->kind == TypeKind::Object) {
                                if (ix->index) {
                                    infer_expr(ix->index.get());
                                }
                                infer_expr(ia->value.get());
                                return;
                            }
                        }
                    }
                }
            }
            TypeAnnotationPtr lhs_ty;
            TypeAnnotationPtr declared_ty;
            bool strict_target = false;
            if (ia->target && ia->target->kind == ExprKind::Member) {
                const auto *mem = static_cast<const MemberExpr *>(ia->target.get());
                auto obj_ty = infer_expr(mem->object.get());
                auto resolved = resolve_type(obj_ty.get());
                if (resolved->kind == TypeKind::Object) {
                    for (const auto &f : resolved->object_fields) {
                        if (f.name == mem->member && f.type) {
                            declared_ty = f.optional ? TypeAnnotation::make_optional(f.type->clone()) : f.type->clone();
                            lhs_ty = declared_ty->clone();
                            strict_target = expr_has_declared_storage(mem->object.get());
                            break;
                        }
                    }
                } else if (resolved->kind == TypeKind::Named && !resolved->is_array && classes_.count(resolved->name)) {
                    auto cf = class_fields_.find(resolved->name);
                    if (cf != class_fields_.end()) {
                        auto fit = cf->second.find(mem->member);
                        if (fit != cf->second.end() && fit->second) {
                            declared_ty = substitute_class_member(resolved.get(), fit->second.get());
                            lhs_ty = declared_ty->clone();
                            strict_target = true;
                        }
                    }
                }
                if (!lhs_ty) {
                    lhs_ty = TypeAnnotation::make_named("any"); // dynamic/unknown property write
                }
            } else {
                lhs_ty = infer_expr(ia->target.get());
                if (ia->target && ia->target->kind == ExprKind::Index) {
                    const auto *ix = static_cast<const IndexExpr *>(ia->target.get());
                    if (expr_has_declared_storage(ix->object.get()) && lhs_ty) {
                        declared_ty = lhs_ty->clone();
                        strict_target = true;
                    }
                }
            }
            auto rhs_ty = infer_expr(ia->value.get(), lhs_ty.get());
            if (lhs_ty && !is_assignable(rhs_ty.get(), lhs_ty.get())) {
                report_node("cannot assign value of type '" + rhs_ty->to_string() + "' to target of type '" + lhs_ty->to_string() + "'", ia);
            }
            if (strict_target && declared_ty) {
                ia->runtime_check_type = std::move(declared_ty);
            }
            return;
        }

        case StmtKind::If: {
            const auto *ifs = static_cast<const IfStmt *>(stmt);
            if (ifs->cond) {
                infer_expr(ifs->cond.get());
            }
            if (ifs->then_branch) {
                push_scope();
                apply_condition_narrowing(ifs->cond.get(), true);
                if (ifs->then_branch->stmt_kind == StmtKind::Block) {
                    check_block_no_scope(static_cast<const BlockStmt *>(ifs->then_branch.get()));
                } else {
                    check_stmt(ifs->then_branch.get());
                }
                pop_scope();
            }
            if (ifs->else_branch) {
                push_scope();
                apply_condition_narrowing(ifs->cond.get(), false);
                if (ifs->else_branch->stmt_kind == StmtKind::Block) {
                    check_block_no_scope(static_cast<const BlockStmt *>(ifs->else_branch.get()));
                } else {
                    check_stmt(ifs->else_branch.get());
                }
                pop_scope();
            }
            // Early-exit narrowing: if one branch definitely leaves the
            // function/loop, the remainder sees the inverse condition.
            bool then_exits = stmt_definitely_exits(ifs->then_branch.get());
            bool else_exits = ifs->else_branch && stmt_definitely_exits(ifs->else_branch.get());
            if (then_exits && !else_exits) {
                apply_condition_narrowing(ifs->cond.get(), false);
            } else if (else_exits && !then_exits) {
                apply_condition_narrowing(ifs->cond.get(), true);
            }
            return;
        }

        case StmtKind::While: {
            const auto *ws = static_cast<const WhileStmt *>(stmt);
            if (ws->cond) {
                infer_expr(ws->cond.get());
            }
            if (ws->body) {
                check_stmt(ws->body.get());
            }
            return;
        }

        case StmtKind::For: {
            const auto *fs = static_cast<const ForStmt *>(stmt);
            push_scope();
            if (fs->init) {
                check_stmt(fs->init.get());
            }
            if (fs->cond) {
                infer_expr(fs->cond.get());
            }
            if (fs->post) {
                check_stmt(fs->post.get());
            }
            if (fs->body) {
                check_stmt(fs->body.get());
            }
            pop_scope();
            return;
        }

        case StmtKind::ForEach: {
            const auto *fe = static_cast<const ForEachStmt *>(stmt);
            auto iter_ty = fe->iterable ? infer_expr(fe->iterable.get()) : TypeAnnotation::make_named("any");
            push_scope();
            if (!fe->val_var.empty()) {
                // for (k, v in obj/arr)
                TypeAnnotationPtr k_ty = is_array_like(iter_ty.get()) ? TypeAnnotation::make_named("int") : TypeAnnotation::make_named("string");
                TypeAnnotationPtr v_ty = array_element_type(iter_ty.get());
                if (!v_ty) {
                    v_ty = TypeAnnotation::make_named("any");
                }
                record_decl_type(fe, fe->var, k_ty.get());
                record_decl_type(fe, fe->val_var, v_ty.get());
                bind_var(fe->var, std::move(k_ty));
                bind_var(fe->val_var, std::move(v_ty));
            } else {
                TypeAnnotationPtr elem_ty = array_element_type(iter_ty.get());
                if (!elem_ty) {
                    if (iter_ty->kind == TypeKind::Named && iter_ty->name == "string") {
                        elem_ty = TypeAnnotation::make_named("string");
                    } else {
                        elem_ty = TypeAnnotation::make_named("any");
                    }
                }
                record_decl_type(fe, fe->var, elem_ty.get());
                bind_var(fe->var, std::move(elem_ty));
            }
            if (fe->body) {
                check_stmt(fe->body.get());
            }
            pop_scope();
            return;
        }

        case StmtKind::Switch: {
            const auto *sw = static_cast<const SwitchStmt *>(stmt);
            if (sw->value) {
                infer_expr(sw->value.get());
            }
            for (const auto &c : sw->cases) {
                if (c.match) {
                    infer_expr(c.match.get());
                }
                if (c.body) {
                    check_block(c.body.get());
                }
            }
            if (sw->default_body) {
                check_block(sw->default_body.get());
            }
            return;
        }

        case StmtKind::Return: {
            const auto *ret = static_cast<const ReturnStmt *>(stmt);
            if (ret->value) {
                auto vt = infer_expr(ret->value.get(), this->current_return_type);
                if (this->current_return_type && !is_assignable(vt.get(), this->current_return_type)) {
                    report_node(
                        "cannot return value of type '" + vt->to_string() + "' from function returning '" + this->current_return_type->to_string() + "'", ret
                    );
                } else if (!this->current_return_type && this->current_spawn_return_types_ && vt) {
                    this->current_spawn_return_types_->push_back(vt->clone());
                }
            } else {
                if (this->current_return_type) {
                    auto void_t = TypeAnnotation::make_named("void");
                    if (!is_assignable(void_t.get(), this->current_return_type)) {
                        report_node("empty return in function returning '" + this->current_return_type->to_string() + "'", ret);
                    }
                } else if (this->current_spawn_return_types_) {
                    this->current_spawn_return_types_->push_back(TypeAnnotation::make_named("null"));
                }
            }
            return;
        }

        case StmtKind::Break:
        case StmtKind::Continue:
            return;

        case StmtKind::Other:
            // No other statement nodes exist in the AST; nothing to check.
            return;
    }
}
} // namespace type_checker_detail
} // namespace nari
