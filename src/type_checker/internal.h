#pragma once

#include "checker.h"

#include "common_data.h"
#include "parser_api.h"
#include "util.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nari {
namespace type_checker_detail {

bool is_primitive_name(const std::string &tp);
std::string normalize_scalar_name(const std::string &tp);

struct FuncSig {
    std::vector<TypeAnnotationPtr> param_types;
    std::vector<bool> param_optional;
    bool has_rest = false;
    TypeAnnotationPtr rest_type;
    TypeAnnotationPtr return_type;
    size_t min_args = 0;
    std::vector<std::string> generic_params;

    FuncSig clone() const {
        FuncSig sig;
        for (const auto &p : param_types) {
            sig.param_types.push_back(p ? p->clone() : TypeAnnotation::make_named("any"));
        }
        sig.param_optional = param_optional;
        sig.has_rest = has_rest;
        if (rest_type) {
            sig.rest_type = rest_type->clone();
        }
        if (return_type) {
            sig.return_type = return_type->clone();
        }
        sig.min_args = min_args;
        sig.generic_params = generic_params;
        return sig;
    }
};

struct VarBinding {
    TypeAnnotationPtr type;
    bool explicit_type = false;
};

struct NumericInfo {
    bool ok = false;      // any/unknown/type-param or (union of) numeric types
    bool is_any = false;  // contains any/unknown/type-param member
    bool all_int = false; // every member is an integer type
};

struct MemberLookup {
    enum class Kind {
        Error,
        Field,
        ClassMethod,
        EnumMethod,
        Builtin,
        Dynamic,
        OptionalNull
    };
    Kind kind = Kind::Error;
    TypeAnnotationPtr type;
    bool enforce_arity = false;
    bool nullable_result = false;
};

class TypeCheckerImpl {
  public:
    explicit TypeCheckerImpl(std::vector<TypeCheckError> &errs, TypeCheckInfo *info = nullptr);
    bool check(const std::vector<FunctionPtr> &functions);

  private:
    std::vector<TypeCheckError> &errors;
    TypeCheckInfo *info = nullptr;

    // Declared symbols
    std::unordered_map<std::string, const TypeDecl *> types_;
    std::unordered_map<std::string, const ClassDecl *> classes_;
    std::unordered_map<std::string, const EnumDecl *> enums_;
    std::unordered_map<std::string, std::string> enum_variant_to_enum_;
    std::unordered_set<std::string> ambiguous_enum_variants_;
    std::unordered_map<std::string, FuncSig> func_sigs_;
    std::unordered_map<std::string, std::unordered_map<std::string, FuncSig>> class_methods_;
    std::unordered_map<std::string, std::unordered_map<std::string, TypeAnnotationPtr>> class_fields_;

    // Lexical scopes for variables
    // explicit_type marks variables with a written annotation, assignments to those are checked strictly.
    // Variables whose type was inferred from an initializer widen by union on assignment instead.
    std::deque<std::unordered_map<std::string, VarBinding>> scopes_;
    std::unordered_set<std::string> active_type_params_;
    const TypeAnnotation *current_return_type = nullptr;
    std::vector<TypeAnnotationPtr> *current_spawn_return_types_ = nullptr;
    std::string current_class_name_;

    void report(const std::string &msg, const std::string &file, int line, int col);

    void report_node(const std::string &msg, const ASTNode *node);

    void push_scope();

    void pop_scope();

    void bind_var(const std::string &name, TypeAnnotationPtr ty, bool explicit_type = false);

    void record_decl_type(const Stmt *stmt, const std::string &name, const TypeAnnotation *type);

    VarBinding *lookup_binding_mut(const std::string &name);

    const TypeAnnotation *lookup_var(const std::string &name) const;

    bool lookup_var_explicit(const std::string &name) const;

    bool type_has_declared_schema(const TypeAnnotation *t) const;

    bool expr_has_declared_storage(const Expr *expr) const;

    TypeAnnotationPtr substitute_type_params(const TypeAnnotation *t, const std::unordered_map<std::string, TypeAnnotationPtr> &subs, int depth = 0) const;

    std::unordered_map<std::string, TypeAnnotationPtr>
    build_type_param_subs(const std::vector<std::string> &params, const std::vector<TypeAnnotationPtr> &args) const;

    TypeAnnotationPtr resolve_type(const TypeAnnotation *t, int depth = 0) const;

    bool is_type_param(const std::string &name) const;

    bool is_known_type_name(const std::string &name) const;

    void validate_type_annotation(const TypeAnnotation *t, const std::string &file, int line, int col);

    void validate_type_annotation(const TypeAnnotation *t, const ASTNode *site);

    void validate_registered_type_decls();

    bool validate_enum_variant_path(const std::string &enum_name, const std::string &variant_name, const ASTNode *site);

    TypeAnnotationPtr enum_variant_reference_type(const std::string &name, const ASTNode *site);

    bool is_subclass(const std::string &child, const std::string &parent) const;

    TypeAnnotationPtr array_element_type(const TypeAnnotation *t) const;

    TypeAnnotationPtr handle_element_type(const TypeAnnotation *t) const;

    bool is_array_like(const TypeAnnotation *t) const;

    bool is_assignable(const TypeAnnotation *actual_raw, const TypeAnnotation *expected_raw, int depth = 0) const;

    TypeAnnotationPtr widened_type(const TypeAnnotation *current, const TypeAnnotation *added) const;

    NumericInfo numeric_info(const TypeAnnotation *t) const;

    bool has_string_member(const TypeAnnotation *t) const;

    bool is_named_shape(const TypeAnnotation *t, const char *name) const;

    bool contains_unknown(const TypeAnnotation *t) const;

    bool has_top_dynamic_member(const TypeAnnotation *t) const;

    bool has_null_type(const TypeAnnotation *t) const;

    TypeAnnotationPtr union_of(const std::vector<TypeAnnotationPtr> &types) const;

    TypeAnnotationPtr element_type_for(const TypeAnnotation *t) const;

    TypeAnnotationPtr function_type_from_sig(const FuncSig &sig) const;

    static bool is_object_builtin_method(const std::string &m);

    static bool is_string_builtin_method(const std::string &m);

    static bool is_array_builtin_method(const std::string &m);

    static bool is_bytes_builtin_method(const std::string &m);

    static bool is_regex_builtin_method(const std::string &m);

    TypeAnnotationPtr global_builtin_return_type(const std::string &name) const;

    TypeAnnotationPtr
    builtin_return_for_single(const TypeAnnotation *resolved, const std::string &member, const std::vector<TypeAnnotationPtr> *arg_types) const;

    TypeAnnotationPtr builtin_return_type(const TypeAnnotation *recv_raw, const std::string &member, const std::vector<TypeAnnotationPtr> *arg_types) const;

    MemberLookup member_lookup_single(const TypeAnnotation *resolved, const std::string &member, const ASTNode *site, bool for_call);

    MemberLookup member_lookup(const TypeAnnotation *obj_raw, const std::string &member, const ASTNode *site, bool for_call, bool optional_access);

    TypeAnnotationPtr index_access_type(const TypeAnnotation *obj_raw, const Expr *index_expr, const Expr *site, bool optional_access);

    static bool is_generic_param_name(const std::vector<std::string> &params, const std::string &name);

    static bool type_contains_generic_param(const TypeAnnotation *t, const std::vector<std::string> &params);

    void bind_generic_inference(std::unordered_map<std::string, TypeAnnotationPtr> &subs, const std::string &name, const TypeAnnotation *actual) const;

    bool unify_type_pattern(
        const TypeAnnotation *pattern_raw,
        const TypeAnnotation *actual_raw,
        const std::vector<std::string> &gparams,
        std::unordered_map<std::string, TypeAnnotationPtr> &subs,
        int depth = 0
    ) const;

    FuncSig substitute_sig(const FuncSig &sig, const std::unordered_map<std::string, TypeAnnotationPtr> &subs) const;

    FuncSig instantiate_generic_sig(const FuncSig &sig, const std::vector<TypeAnnotationPtr> &arg_types) const;

    std::unordered_map<std::string, TypeAnnotationPtr> class_type_subs(const TypeAnnotation *class_ty) const;

    TypeAnnotationPtr substitute_class_member(const TypeAnnotation *class_ty, const TypeAnnotation *member_ty) const;

    TypeAnnotationPtr make_class_self_type(const ClassDecl *cd) const;

    TypeAnnotationPtr make_parameterized_class_type(
        const std::string &name, const std::vector<std::string> &gparams, const std::unordered_map<std::string, TypeAnnotationPtr> &subs
    ) const;

    FuncSig build_sig_from_params(const std::vector<Param> &params, const TypeAnnotation *ret) const;

    void collect_declarations(const std::vector<FunctionPtr> &functions);

    void check_classes();

    void check_functions(const std::vector<FunctionPtr> &functions);

    static bool stmt_definitely_returns(const Stmt *s);

    static bool stmt_definitely_exits(const Stmt *s);

    static bool block_has_break(const Stmt *s);

    static bool block_definitely_returns(const BlockStmt *b);

    bool fallthrough_return_ok(const TypeAnnotation *ret) const;

    void check_block(const BlockStmt *blk);

    void check_block_no_scope(const BlockStmt *blk);

    TypeAnnotationPtr strip_null(const TypeAnnotation *t) const;

    static TypeAnnotationPtr typeof_name_to_type(const std::string &s);

    static bool is_typeof_call_expr(const Expr *e, const IdentExpr *&arg_ident);

    bool type_matches_typeof_name(const TypeAnnotation *t, const std::string &name) const;

    TypeAnnotationPtr narrow_to_typeof(const TypeAnnotation *cur, const std::string &name, bool positive) const;

    TypeAnnotationPtr narrow_to_literal_type(const TypeAnnotation *cur, const TypeAnnotation *lit, bool positive) const;

    void bind_narrowed(const std::string &name, TypeAnnotationPtr narrowed);

    void apply_condition_narrowing(const Expr *cond, bool truthy);

    static bool is_never_call_expr(const Expr *e);

    void check_stmt(const Stmt *stmt);

    TypeAnnotationPtr infer_construction(
        const std::string &class_name, const std::vector<ExprPtr> &args, bool has_spread, const ASTNode *site, const TypeAnnotation *expected_ctx
    );

    TypeAnnotationPtr infer_expr(const Expr *expr, const TypeAnnotation *expected_ctx = nullptr);

    void bind_pattern(const Pattern *pat);

    void check_call_args(
        const std::string &callee_name,
        const FuncSig &sig,
        const std::vector<ExprPtr> &args,
        bool has_spread,
        const ASTNode *site,
        bool enforce_arity = true,
        const std::vector<TypeAnnotationPtr> *pre_types = nullptr
    );
};

} // namespace type_checker_detail
} // namespace nari
