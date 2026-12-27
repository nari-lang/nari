#include "internal.h"

#include "prelude_enums.h"

#include <map>
#include <string>

namespace nari {
namespace type_checker_detail {

namespace {

constexpr size_t MAX_ERRORS = 30;

static bool is_synthetic_function(const Function *fn) {
    if (!fn || fn->name.empty()) {
        return true;
    }
    if (fn->is_enum_ctor) {
        return true;
    }
    if (starts_with(fn->name, "__top_level__") || starts_with(fn->name, "__eval_")) {
        return true;
    }
    return false;
}

// The prelude enums are parsed on the normal compiler path, but editor
// analysis checks a single document without re-parsing the prelude. Keep a
// fallback declaration table generated from prelude.nari for those enums.
static const std::map<std::string, EnumDecl> &fallback_prelude_enums() {
    static const std::map<std::string, EnumDecl> declarations = [] {
        std::map<std::string, EnumDecl> out;
        size_t count = 0;
        const prelude_enums::EnumSpec *specs = prelude_enums::all(count);
        for (size_t i = 0; i < count; ++i) {
            const prelude_enums::EnumSpec &spec = specs[i];
            std::string name(spec.name);
            EnumDecl decl(name);
            for (size_t vi = 0; vi < spec.variant_count; ++vi) {
                decl.variants.emplace_back(std::string(spec.variants[vi]));
            }
            out.emplace(std::move(name), std::move(decl));
        }
        return out;
    }();
    return declarations;
}

} // namespace

TypeCheckerImpl::TypeCheckerImpl(std::vector<TypeCheckError> &errs, TypeCheckInfo *info) : errors(errs), info(info) {
}

bool TypeCheckerImpl::check(const std::vector<FunctionPtr> &functions) {
    collect_declarations(functions);
    validate_registered_type_decls();
    check_classes();
    check_functions(functions);
    return this->errors.empty();
}

void TypeCheckerImpl::report(const std::string &msg, const std::string &file, int line, int col) {
    if (this->errors.size() >= MAX_ERRORS) {
        return;
    }
    this->errors.push_back(TypeCheckError{msg, file, line, col});
}

void TypeCheckerImpl::report_node(const std::string &msg, const ASTNode *node) {
    if (node) {
        report(msg, node->filename, node->line, node->col);
    } else {
        report(msg, "", 0, 0);
    }
}

void TypeCheckerImpl::push_scope() {
    scopes_.emplace_back();
}

void TypeCheckerImpl::pop_scope() {
    if (!scopes_.empty()) {
        scopes_.pop_back();
    }
}

void TypeCheckerImpl::bind_var(const std::string &name, TypeAnnotationPtr ty, bool explicit_type) {
    if (scopes_.empty()) {
        push_scope();
    }
    VarBinding b;
    b.type = ty ? std::move(ty) : TypeAnnotation::make_named("any");
    b.explicit_type = explicit_type;
    scopes_.back()[name] = std::move(b);
}

VarBinding *TypeCheckerImpl::lookup_binding_mut(const std::string &name) {
    for (int i = static_cast<int>(scopes_.size()) - 1; i >= 0; --i) {
        auto it = scopes_[i].find(name);
        if (it != scopes_[i].end()) {
            return &it->second;
        }
    }
    return nullptr;
}

const TypeAnnotation *TypeCheckerImpl::lookup_var(const std::string &name) const {
    for (int i = static_cast<int>(scopes_.size()) - 1; i >= 0; --i) {
        auto it = scopes_[i].find(name);
        if (it != scopes_[i].end()) {
            return it->second.type.get();
        }
    }
    return nullptr;
}

bool TypeCheckerImpl::lookup_var_explicit(const std::string &name) const {
    for (int i = static_cast<int>(scopes_.size()) - 1; i >= 0; --i) {
        auto it = scopes_[i].find(name);
        if (it != scopes_[i].end()) {
            return it->second.explicit_type;
        }
    }
    return false;
}

FuncSig TypeCheckerImpl::build_sig_from_params(const std::vector<Param> &params, const TypeAnnotation *ret) const {
    FuncSig sig;
    for (const auto &p : params) {
        if (p.is_rest) {
            sig.has_rest = true;
            sig.rest_type = p.type ? p.type->clone() : TypeAnnotation::make_named("any");
            continue;
        }
        bool opt = p.is_optional || p.default_value != nullptr;
        sig.param_types.push_back(p.type ? p.type->clone() : TypeAnnotation::make_named("any"));
        sig.param_optional.push_back(opt);
        if (!opt) {
            sig.min_args = sig.param_types.size();
        }
    }
    sig.return_type = ret ? ret->clone() : TypeAnnotation::make_named("any");
    return sig;
}

void TypeCheckerImpl::collect_declarations(const std::vector<FunctionPtr> &functions) {
    for (const auto &[name, td] : Parser::get_all_registered_types()) {
        types_[name] = td;
    }
    for (const auto &[name, cd] : Parser::get_all_registered_classes()) {
        classes_[name] = cd;
        for (const auto &f : cd->fields) {
            class_fields_[name][f.name] = f.type ? f.type->clone() : TypeAnnotation::make_named("any");
        }
        for (const auto &m : cd->methods) {
            class_methods_[name][m.name] = build_sig_from_params(m.params, m.is_constructor ? nullptr : m.return_type.get());
        }
    }
    // Inherit fields/methods from parent classes
    for (const auto &[name, cd] : classes_) {
        std::string parent = cd->parent_name;
        int guard = 0;
        while (!parent.empty() && guard++ < 32) {
            auto pit = classes_.find(parent);
            if (pit == classes_.end()) {
                break;
            }
            for (const auto &f : pit->second->fields) {
                if (!class_fields_[name].count(f.name)) {
                    class_fields_[name][f.name] = f.type ? f.type->clone() : TypeAnnotation::make_named("any");
                }
            }
            for (const auto &m : pit->second->methods) {
                if (!class_methods_[name].count(m.name)) {
                    class_methods_[name][m.name] = build_sig_from_params(m.params, m.is_constructor ? nullptr : m.return_type.get());
                }
            }
            parent = pit->second->parent_name;
        }
    }
    enum_variant_to_enum_.clear();
    ambiguous_enum_variants_.clear();
    for (const auto &[name, ed] : Parser::get_all_registered_enums()) {
        enums_[name] = ed;
    }
    for (const auto &[name, decl] : fallback_prelude_enums()) {
        if (!enums_.count(name)) {
            enums_[name] = &decl;
        }
    }
    std::unordered_map<std::string, std::string> unscoped_variants;
    for (const auto &[name, ed] : enums_) {
        if (!ed) {
            continue;
        }
        for (const auto &v : ed->variants) {
            enum_variant_to_enum_[name + "::" + v.name] = name;
            auto it = unscoped_variants.find(v.name);
            if (it == unscoped_variants.end()) {
                unscoped_variants[v.name] = name;
            } else if (it->second != name) {
                ambiguous_enum_variants_.insert(v.name);
            }
        }
    }
    for (const auto &[variant_name, enum_name] : unscoped_variants) {
        if (!ambiguous_enum_variants_.count(variant_name)) {
            enum_variant_to_enum_[variant_name] = enum_name;
        }
    }
    for (const auto &fn : functions) {
        if (!fn || is_synthetic_function(fn.get())) {
            continue;
        }
        func_sigs_[fn->name] = build_sig_from_params(fn->params, fn->return_type.get());
        func_sigs_[fn->name].generic_params = fn->generic_params;
    }
}

void TypeCheckerImpl::check_classes() {
    for (const auto &[cname, cd] : classes_) {
        auto saved_tparams = active_type_params_;
        for (const auto &gp : cd->generic_params) {
            active_type_params_.insert(gp);
        }
        current_class_name_ = cname;

        // Check field default values
        for (const auto &field : cd->fields) {
            if (!field.type) {
                report("class field '" + cname + "." + field.name + "' must have a type annotation", field.filename, field.line, field.col);
                continue;
            }
            validate_type_annotation(field.type.get(), field.filename, field.line, field.col);
            if (field.default_value) {
                push_scope();
                bind_var("this", make_class_self_type(cd));
                auto dt = infer_expr(field.default_value.get(), field.type.get());
                pop_scope();
                if (!is_assignable(dt.get(), field.type.get())) {
                    report(
                        "cannot assign '" + dt->to_string() + "' to field '" + cname + "." + field.name + "' of type '" + field.type->to_string() + "'",
                        field.filename,
                        field.line,
                        field.col
                    );
                }
            }
        }

        // Check methods
        for (const auto &m : cd->methods) {
            for (const auto &p : m.params) {
                if (p.type) {
                    validate_type_annotation(p.type.get(), m.filename, m.line, m.col);
                }
                if (p.is_rest) {
                    continue;
                }
                if (!p.name.empty() && p.name[0] == '_') {
                    continue;
                }
                if (!p.type) {
                    report("parameter '" + p.name + "' of method '" + cname + "." + m.name + "' requires a type annotation", m.filename, m.line, m.col);
                }
            }
            if (m.return_type) {
                validate_type_annotation(m.return_type.get(), m.filename, m.line, m.col);
            }
            if (!m.is_constructor && !m.return_type) {
                report("method '" + cname + "." + m.name + "' requires a return type annotation (add '-> <type>')", m.filename, m.line, m.col);
            }
            if (m.body) {
                push_scope();
                if (!m.is_static) {
                    bind_var("this", make_class_self_type(cd));
                }
                for (const auto &p : m.params) {
                    if (p.is_rest) {
                        bind_var(p.name, p.type ? p.type->clone() : TypeAnnotation::make_named("array"), p.type != nullptr);
                    } else {
                        auto pt = p.type ? p.type->clone() : TypeAnnotation::make_named("any");
                        if (p.default_value) {
                            auto dt = infer_expr(p.default_value.get());
                            if (p.type && !is_assignable(dt.get(), p.type.get())) {
                                report(
                                    "default value of type '" + dt->to_string() + "' is not assignable to parameter '" + p.name + "' of type '" +
                                        p.type->to_string() + "'",
                                    m.filename,
                                    m.line,
                                    m.col
                                );
                            }
                        } else if (p.is_optional) {
                            pt = TypeAnnotation::make_optional(std::move(pt));
                        }
                        bind_var(p.name, std::move(pt), p.type != nullptr);
                    }
                }
                const TypeAnnotation *saved_ret = this->current_return_type;
                this->current_return_type = m.is_constructor ? nullptr : m.return_type.get();
                check_block(m.body.get());
                if (!m.is_constructor && m.return_type && !m.body->stmts.empty() && !fallthrough_return_ok(m.return_type.get()) &&
                    !block_definitely_returns(m.body.get())) {
                    report(
                        "method '" + cname + "." + m.name + "' may reach the end without returning a value of type '" + m.return_type->to_string() + "'",
                        m.filename,
                        m.line,
                        m.col
                    );
                }
                this->current_return_type = saved_ret;
                pop_scope();
            }
        }

        current_class_name_.clear();
        active_type_params_ = std::move(saved_tparams);
    }
}

void TypeCheckerImpl::check_functions(const std::vector<FunctionPtr> &functions) {
    // Global scope shared across top-level blocks
    push_scope();

    // Bind enum variant names and class names in top-level scope
    for (const auto &[cname, cd] : classes_) {
        bind_var(cname, TypeAnnotation::make_named(cname));
    }

    // First pass: check top-level statements (so globals get inferred before functions reference them)
    for (const auto &fn : functions) {
        if (!fn || !fn->body) {
            continue;
        }
        if (starts_with(fn->name, "__top_level__")) {
            this->current_return_type = nullptr;
            check_block_no_scope(fn->body.get());
        }
    }

    // Second pass: check all user-defined named functions
    for (const auto &fn : functions) {
        if (!fn || is_synthetic_function(fn.get())) {
            continue;
        }
        auto saved_fn_tparams = active_type_params_;
        for (const auto &gp : fn->generic_params) {
            active_type_params_.insert(gp);
        }
        for (const auto &p : fn->params) {
            if (p.type) {
                validate_type_annotation(p.type.get(), fn.get());
            }
            if (p.is_rest) {
                continue;
            }
            if (!p.name.empty() && p.name[0] == '_') {
                continue;
            }
            if (!p.type) {
                report_node("parameter '" + p.name + "' of function '" + fn->name + "' requires a type annotation", fn.get());
            }
        }
        if (fn->return_type) {
            validate_type_annotation(fn->return_type.get(), fn.get());
        }
        if (!fn->return_type) {
            report_node("function '" + fn->name + "' requires a return type annotation (add '-> <type>')", fn.get());
        }

        if (fn->body) {
            push_scope();
            for (const auto &p : fn->params) {
                if (p.is_rest) {
                    bind_var(p.name, p.type ? p.type->clone() : TypeAnnotation::make_named("array"), p.type != nullptr);
                } else {
                    auto pt = p.type ? p.type->clone() : TypeAnnotation::make_named("any");
                    if (p.default_value) {
                        auto dt = infer_expr(p.default_value.get());
                        if (p.type && !is_assignable(dt.get(), p.type.get())) {
                            report_node(
                                "default value of type '" + dt->to_string() + "' is not assignable to parameter '" + p.name + "' of type '" +
                                    p.type->to_string() + "'",
                                p.default_value.get()
                            );
                        }
                    } else if (p.is_optional) {
                        pt = TypeAnnotation::make_optional(std::move(pt));
                    }
                    bind_var(p.name, std::move(pt), p.type != nullptr);
                }
            }
            const TypeAnnotation *saved_ret = this->current_return_type;
            this->current_return_type = fn->return_type.get();
            check_block_no_scope(fn->body.get());
            if (fn->return_type && !fn->body->stmts.empty() && !fallthrough_return_ok(fn->return_type.get()) && !block_definitely_returns(fn->body.get())) {
                report_node("function '" + fn->name + "' may reach the end without returning a value of type '" + fn->return_type->to_string() + "'", fn.get());
            }
            this->current_return_type = saved_ret;
            pop_scope();
        }
        active_type_params_ = std::move(saved_fn_tparams);
    }

    pop_scope();
}
} // namespace type_checker_detail
} // namespace nari

namespace nari {

bool type_check_program(const std::vector<FunctionPtr> &functions, std::vector<TypeCheckError> &errors, TypeCheckInfo *info) {
    type_checker_detail::TypeCheckerImpl checker(errors, info);
    return checker.check(functions);
}

} // namespace nari
