#include "ast.h"
#include "bytecode.h"
#include "bytecode_verify.h"
#include "common_data.h"
#include "parser_api.h"
#include "runtime.h"
#include "type_checker/checker.h"
#include "util.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <type_traits>

using namespace nari;

// NumberExpr promotes out-of-int48 integer literals to float at parse time using its own copy of the int48 bounds
static_assert(
    NumberExpr::AST_INT48_MIN == Value::INT48_MIN && NumberExpr::AST_INT48_MAX == Value::INT48_MAX,
    "ast.h NumberExpr int48 bounds must match Value::INT48_MIN/MAX"
);

namespace nari {
namespace bytecode {

static std::string callee_label(const Expr *expr) {
    if (expr != nullptr && expr->kind == ExprKind::Ident) {
        return static_cast<const IdentExpr *>(expr)->name;
    }
    if (expr != nullptr && expr->kind == ExprKind::Member) {
        return "." + static_cast<const MemberExpr *>(expr)->member;
    }
    if (expr != nullptr && expr->kind == ExprKind::Index) {
        return "indexed expression";
    }
    return "computed expression";
}

// compiler state for a single function
struct CompilerContext {
    FunctionMeta *function;
    Chunk *chunk;
    std::unordered_map<std::string, uint16_t> locals;      // name -> slot index
    std::vector<std::string> local_names;                  // for tracking order
    std::unordered_map<std::string, uint16_t> capture_map; // captured var name -> capture index
    std::set<std::string> const_locals;
    std::set<std::string> const_captures;
    std::set<std::string> lexical_bindings;
    uint16_t local_count;
    ModuleOrigin origin_module = ModuleOrigin::None;

    CompilerContext(FunctionMeta *f, Chunk *c) : function(f), chunk(c), local_count(0) {
    }

    // Block scoping.
    // `locals` is one entry per name for the whole function and slots are never reused,
    // so only the name to slot mapping needs unwinding at the end of a block.
    struct ShadowedBinding {
        std::string name;
        uint16_t prev_slot;
        bool had_prev;
        bool prev_const;
        bool prev_lexical;
    };
    std::vector<ShadowedBinding> shadow_stack;
    std::vector<size_t> scope_marks;

    void push_scope() {
        scope_marks.push_back(shadow_stack.size());
    }
    void pop_scope() {
        if (scope_marks.empty()) {
            return;
        }
        const size_t mark = scope_marks.back();
        scope_marks.pop_back();
        while (shadow_stack.size() > mark) {
            const ShadowedBinding &s = shadow_stack.back();
            if (s.had_prev) {
                locals[s.name] = s.prev_slot;
                if (s.prev_const) {
                    const_locals.insert(s.name);
                } else {
                    const_locals.erase(s.name);
                }
                if (s.prev_lexical) {
                    lexical_bindings.insert(s.name);
                } else {
                    lexical_bindings.erase(s.name);
                }
            } else {
                locals.erase(s.name);
                const_locals.erase(s.name);
                lexical_bindings.erase(s.name);
            }
            shadow_stack.pop_back();
        }
    }

    // Slots of this function's locals that some inner closure captures.
    // Loops check this to decide whether they need OP_CLOSE_UPVALUES
    std::vector<uint8_t> captured_locals;

    void note_local_captured(uint16_t slot) {
        if (captured_locals.size() <= slot) {
            captured_locals.resize(slot + 1, 0);
        }
        captured_locals[slot] = 1;
    }

    bool any_captured_local_at_or_above(uint16_t first) const {
        for (size_t i = first; i < captured_locals.size(); i++) {
            if (captured_locals[i]) {
                return true;
            }
        }
        return false;
    }

    uint16_t declare_local(const std::string &name) {
        if (local_count > 65534) {
            fprintf(stderr, "error: too many local variables in function (max 65534)!\n");
            return 0xFFFF;
        }
        if (!scope_marks.empty()) {
            auto it = locals.find(name);
            ShadowedBinding s;
            s.name = name;
            s.prev_slot = static_cast<uint16_t>((it != locals.end() ? it->second : 0));
            s.had_prev = it != locals.end();
            s.prev_const = const_locals.count(name) != 0;
            s.prev_lexical = lexical_bindings.count(name) != 0;

            shadow_stack.push_back(std::move(s));
        }
        uint16_t idx = local_count++;
        locals[name] = idx;
        local_names.push_back(name);
        return idx;
    }

    uint16_t resolve_local(const std::string &name) {
        auto it = locals.find(name);
        if (it != locals.end()) {
            return it->second;
        }
        return 0xFFFF; // not found
    }

    uint16_t add_constant(const Constant &c) {
        for (uint16_t i = 0; i < function->constants.size(); ++i) {
            const Constant &existing = function->constants[i];
            if (existing.type != c.type) {
                continue;
            }
            bool equal = false;
            switch (c.type) {
                case Constant::Type::NONE:
                    equal = true;
                    break;
                case Constant::Type::INT:
                    equal = existing.as_int == c.as_int;
                    break;
                case Constant::Type::FLOAT:
                    equal = std::memcmp(&existing.as_float, &c.as_float, sizeof(c.as_float)) == 0;
                    break;
                case Constant::Type::STRING:
                    equal = existing.string_idx == c.string_idx;
                    break;
                case Constant::Type::FUNCTION:
                    equal = existing.func_idx == c.func_idx;
                    break;
            }
            if (equal) {
                return i;
            }
        }
        function->constants.push_back(c);
        return static_cast<uint16_t>(function->constants.size() - 1);
    }

    // track source lines for error messages / stack traces
    void emit_line(int line) {
        if (line <= 0) {
            return;
        }
        size_t pc = function->code.size();
        if (!function->line_map.empty() && function->line_map.back().line == line) {
            return; // same line, no new entry needed
        }
        function->line_map.push_back({static_cast<uint32_t>(pc), line});
    }

    void emit_byte(uint8_t byte) {
        function->code.push_back(byte);
    }

    void emit_short(uint16_t val) {
        emit_byte((val >> 8) & 0xFF);
        emit_byte(val & 0xFF);
    }

    void emit_op(OpCode op) {
        emit_byte(static_cast<uint8_t>(op));
    }

    void emit_op_byte(OpCode op, uint8_t operand) {
        emit_op(op);
        emit_byte(operand);
    }

    void emit_op_short(OpCode op, uint16_t operand) {
        emit_op(op);
        emit_short(operand);
    }

    size_t emit_jump(OpCode op) {
        emit_op(op);
        emit_short(0xFFFF); // placeholder
        return function->code.size() - 2;
    }

    void patch_jump(size_t offset) {
        if (offset + 2 > function->code.size()) {
            fprintf(stderr, "error: invalid jump patch offset\n");
            return;
        }
        // calculate jump distance from the placeholder to current position
        int32_t jump = static_cast<int32_t>(function->code.size() - offset - 2);
        if (jump < -32768 || jump > 32767) {
            fprintf(stderr, "error: jump offset too large\n");
            return;
        }

        int16_t jump_short = static_cast<int16_t>(jump);
        function->code[offset] = (jump_short >> 8) & 0xFF;
        function->code[offset + 1] = jump_short & 0xFF;
    }
};

// Resolve a written type annotation to the runtime type string embedded in
// OP_CHECK_TYPE instructions: type aliases and struct type declarations are
// expanded (with generic substitution) so the VM matcher only has to understand
// primitive names, compound forms, class names, and enum names.
static TypeAnnotationPtr resolve_runtime_type(const TypeAnnotation *t, int depth = 0) {
    if (!t || depth > 16) {
        return t ? t->clone() : TypeAnnotation::make_named("any");
    }
    // Substitute a generic parameter name with its argument, recursively.
    auto substitute = [&](TypeAnnotationPtr target, const std::vector<std::string> &params, const std::vector<TypeAnnotationPtr> &args) {
        std::function<void(TypeAnnotation *)> walk = [&](TypeAnnotation *node) {
            if (!node) {
                return;
            }
            if (node->kind == TypeKind::Named && node->generic_args.empty() && !node->is_array && node->fixed_array_count == 0) {
                for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
                    if (node->name == params[i] && args[i]) {
                        *node = std::move(*args[i]->clone());
                        break;
                    }
                }
            }
            for (auto &ga : node->generic_args) {
                walk(ga.get());
            }
            walk(node->element_type.get());
            for (auto &u : node->union_types) {
                walk(u.get());
            }
            for (auto &tt : node->tuple_types) {
                walk(tt.get());
            }
            for (auto &f : node->object_fields) {
                walk(f.type.get());
            }
            for (auto &fp : node->func_params) {
                walk(fp.type.get());
            }
            walk(node->return_type.get());
        };
        walk(target.get());
        return target;
    };

    if (t->kind == TypeKind::Named) {
        const auto &types = Parser::get_all_registered_types();
        auto it = types.find(t->name);
        if (it != types.end() && it->second && !t->is_array && t->fixed_array_count == 0) {
            const TypeDecl *td = it->second;
            if (td->is_alias() && td->alias_target) {
                auto expanded = substitute(td->alias_target->clone(), td->generic_params, t->generic_args);
                return resolve_runtime_type(expanded.get(), depth + 1);
            }
            if (td->kind == TypeDeclKind::Struct) {
                auto obj = std::make_unique<TypeAnnotation>();
                obj->kind = TypeKind::Object;
                for (const auto &f : td->fields) {
                    obj->object_fields.emplace_back(f.name, f.type ? f.type->clone() : TypeAnnotation::make_named("any"), false);
                }
                auto substituted = substitute(std::move(obj), td->generic_params, t->generic_args);
                return resolve_runtime_type(substituted.get(), depth + 1);
            }
        }
        // Rebuild with resolved generic arguments.
        auto copy = t->clone();
        for (auto &ga : copy->generic_args) {
            ga = resolve_runtime_type(ga.get(), depth + 1);
        }
        if (copy->name == "Array" && copy->generic_args.size() == 1 && copy->generic_args[0]) {
            return TypeAnnotation::make_array(copy->generic_args[0]->clone());
        }
        return copy;
    }
    auto copy = t->clone();
    if (copy->element_type) {
        copy->element_type = resolve_runtime_type(copy->element_type.get(), depth + 1);
    }
    for (auto &u : copy->union_types) {
        u = resolve_runtime_type(u.get(), depth + 1);
    }
    for (auto &tt : copy->tuple_types) {
        tt = resolve_runtime_type(tt.get(), depth + 1);
    }
    for (auto &f : copy->object_fields) {
        if (f.type) {
            f.type = resolve_runtime_type(f.type.get(), depth + 1);
        }
    }
    for (auto &fp : copy->func_params) {
        if (fp.type) {
            fp.type = resolve_runtime_type(fp.type.get(), depth + 1);
        }
    }
    if (copy->return_type) {
        copy->return_type = resolve_runtime_type(copy->return_type.get(), depth + 1);
    }
    return copy;
}

static std::string runtime_type_string(const TypeAnnotation *t) {
    return resolve_runtime_type(t)->to_string();
}

class Compiler {
  private:
    Chunk *chunk;
    CompilerContext *ctx;
    CompilerContext *parent_ctx; // for closure capture detection
    // stack of { break_patches, continue_target } for nested loops
    struct LoopInfo {
        // continue_target == kContinueForward means the target isn't known yet
        static constexpr size_t kContinueForward = SIZE_MAX;
        std::vector<size_t> break_patches;
        std::vector<size_t> continue_patches;
        size_t continue_target = 0;
        int outer_try_depth; // try_depth at the point the loop was entered
        bool is_switch = false;
    };
    std::vector<LoopInfo> loop_stack;

    bool is_main_scope;               // true when compiling the <main> function body
    int try_depth = 0;                // nesting depth of try blocks (TCO forbidden when > 0)
    std::string current_return_type_; // e.g. "int", "string", "int | null"
    std::set<std::string> global_consts;
    int hidden_local_counter_ = 0;

    void compile_expr(const Expr *expr);
    uint16_t declare_hidden_local();
    void emit_pattern_match_local(const Pattern *pat, uint16_t value_slot, std::vector<size_t> &fail_jumps);
    void emit_return();
    void emit_load_const_str(const std::string &s) {
        uint32_t str_idx = chunk->add_string(s);
        ctx->emit_op_short(OpCode::OP_LOAD_CONST, ctx->add_constant(Constant::make_string(str_idx)));
    }
    void emit_load_const_int(int64_t val) {
        ctx->emit_op_short(OpCode::OP_LOAD_CONST, ctx->add_constant(Constant::make_int(val)));
    }
    void emit_op_str(OpCode op, const std::string &s) {
        ctx->emit_op_short(op, static_cast<uint16_t>(chunk->add_string(s)));
    }
    void emit_op_str_byte(OpCode op, const std::string &s, uint8_t operand) {
        ctx->emit_op(op);
        ctx->emit_short(static_cast<uint16_t>(chunk->add_string(s)));
        ctx->emit_byte(operand);
    }
    void emit_store_var_pop(uint16_t idx) {
        ctx->emit_op_short(OpCode::OP_STORE_VAR, idx);
        ctx->emit_op(OpCode::OP_POP);
    }
    void emit_pop_try(int count) {
        for (int i = 0; i < count; ++i) {
            ctx->emit_op(OpCode::OP_POP_TRY);
        }
    }
    void emit_jump_back(size_t target) {
        int32_t offset = static_cast<int32_t>(target) - static_cast<int32_t>(ctx->function->code.size()) - 3;
        ctx->emit_op(OpCode::OP_JUMP);
        ctx->emit_short(static_cast<uint16_t>(offset));
    }
    void emit_lambda_with_hint(const std::string &name, const Expr *expr) {
        if (expr && expr->kind == ExprKind::Function) {
            lambda_name_hint = name;
        }
        compile_expr(expr);
        lambda_name_hint.clear();
    }
    void emit_local_global_sync(const std::string &name, uint16_t idx) {
        if (is_main_scope) {
            ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx);
            emit_op_str(OpCode::OP_STORE_GLOBAL, name);
            ctx->emit_op(OpCode::OP_POP);
        }
    }
    void emit_variant_eq(OpCode op, const std::string &expected, bool dup_first) {
        if (dup_first) {
            ctx->emit_op(OpCode::OP_DUP);
        }
        ctx->emit_op(op);
        emit_load_const_str(expected);
        ctx->emit_op(OpCode::OP_EQ);
    }
    void emit_variant_check_jump(OpCode op, const std::string &expected, std::vector<size_t> &fail_jumps) {
        emit_variant_eq(op, expected, false);
        fail_jumps.push_back(ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE));
    }
    template <typename Fn>
    void emit_optional_chain(bool is_optional, Fn &&emit_access) {
        if (!is_optional) {
            emit_access();
            return;
        }
        ctx->emit_op(OpCode::OP_DUP);
        size_t none_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_NONE);
        emit_access();
        size_t end_jump = ctx->emit_jump(OpCode::OP_JUMP);
        ctx->patch_jump(none_jump);
        ctx->patch_jump(end_jump);
    }
    void emit_spread_array_elements(const std::vector<ExprPtr> &elements) {
        ctx->emit_op_short(OpCode::OP_MAKE_ARRAY, 0);
        for (const auto &elem : elements) {
            if (elem && elem->kind == ExprKind::Spread) {
                compile_expr(static_cast<const SpreadExpr *>(elem.get())->operand.get());
                ctx->emit_op(OpCode::OP_ARRAY_SPREAD);
            } else {
                compile_expr(elem.get());
                ctx->emit_op(OpCode::OP_ARRAY_PUSH);
            }
        }
    }
    void emit_default_param_init(const std::vector<Param> &params, bool check_type) {
        for (const auto &param : params) {
            if (!param.default_value) {
                continue;
            }
            uint16_t idx = ctx->resolve_local(param.name);
            ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx);
            size_t skip = ctx->emit_jump(OpCode::OP_JUMP_IF_NONE);
            size_t end = ctx->emit_jump(OpCode::OP_JUMP);
            ctx->patch_jump(skip);
            compile_expr(param.default_value.get());
            if (check_type) {
                emit_runtime_check(param.type.get(), 0);
            }
            emit_store_var_pop(idx);
            ctx->patch_jump(end);
        }
    }
    static void collect_var_decl_names(const VarDeclStmt *decl, std::set<std::string> &out) {
        if (decl->destructure_kind == DestructureKind::Array) {
            out.insert(decl->array_names.begin(), decl->array_names.end());
        } else if (decl->destructure_kind == DestructureKind::Object) {
            for (const auto &[_, name] : decl->object_bindings) {
                out.insert(name);
            }
        } else {
            out.insert(decl->name);
        }
    }
    void emit_runtime_check_str(const std::string &tstr, uint8_t ctx_byte, bool skip_never = true) {
        if (tstr.empty() || is_one_of(tstr, {"any", "unknown", "void"}) || (skip_never && tstr == "never")) {
            return;
        }
        emit_op_str_byte(OpCode::OP_CHECK_TYPE, tstr, ctx_byte);
    }
    // Emit OP_CHECK_TYPE for a value on top of the stack when a concrete type
    // was declared (annotated variable, class field, parameter/return).
    void emit_runtime_check(const TypeAnnotation *type, uint8_t ctx_byte, bool skip_never = true) {
        if (!type) {
            return;
        }
        emit_runtime_check_str(runtime_type_string(type), ctx_byte, skip_never);
    }
    void
    finish_loop(size_t loop_start, uint16_t loop_slot_watermark, bool has_cond, size_t exit_jump, const Stmt *post_stmt = nullptr, bool pop_iterator = false) {
        for (size_t cp : loop_stack.back().continue_patches) {
            ctx->patch_jump(cp);
        }
        emit_close_upvalues_for_loop(loop_slot_watermark);
        if (post_stmt) {
            compile_stmt(post_stmt);
        }
        emit_jump_back(loop_start);
        if (has_cond) {
            ctx->patch_jump(exit_jump);
        }
        for (size_t bp : loop_stack.back().break_patches) {
            ctx->patch_jump(bp);
        }
        emit_close_upvalues_for_loop(loop_slot_watermark);
        if (pop_iterator) {
            ctx->emit_op(OpCode::OP_POP);
            ctx->emit_op(OpCode::OP_POP);
        }
        loop_stack.pop_back();
    }
    void compile_closure(
        const char *base_name,
        const char *name_prefix,
        const std::string &trace_name,
        ModuleOrigin origin_module,
        const std::string &source_file,
        const std::vector<Param> *params,
        const Stmt *body,
        const std::string &return_type,
        const char *too_many_caps_msg
    );
    // Ends a loop iteration by dropping the upvalue cells for locals the loop declared
    void emit_close_upvalues_for_loop(uint16_t first_slot) {
        if (!ctx->any_captured_local_at_or_above(first_slot)) {
            return;
        }
        ctx->emit_op_short(OpCode::OP_CLOSE_UPVALUES, first_slot);
    }

    void compile_stmt(const Stmt *stmt);
    // FnLike is nari::Function or nari::ClassMethod: both expose
    // name/params/body/return_type/filename/line.
    // Strict-mode annotation enforcement applies to Function only (see definition).
    // Returns false on resource exhaustion (e.g. too many closure captures).
    template <typename FnLike>
    bool compile_function_body(const FnLike *func, FunctionMeta &meta);
    bool compile_classes();
    bool failed = false;
    void collect_idents(const Stmt *stmt, std::set<std::string> &idents);
    void collect_idents_expr(const Expr *expr, std::set<std::string> &idents);
    void collect_bindings(const Stmt *stmt, std::set<std::string> &bindings);
    bool is_const_binding(const std::string &name) const;
    void emit_const_assignment_error(const std::string &name);
    std::string callee_label_for(const Expr *expr);
    // Set before compiling a directly-assigned lambda; shows in traces.
    std::string lambda_name_hint;

  public:
    Compiler() : chunk(nullptr), ctx(nullptr), parent_ctx(nullptr), is_main_scope(false) {
    }

    Chunk *compile(const FuncList &functions);
    AppendedCode compile_append(Chunk *existing, const FuncList &functions, const std::string &entry_name);
};

std::string Compiler::callee_label_for(const Expr *expr) {
    if (ctx && ctx->origin_module != ModuleOrigin::None && expr != nullptr && expr->kind == ExprKind::Ident) {
        const auto *ident = static_cast<const IdentExpr *>(expr);
        if (ctx->resolve_local(ident->name) == 0xFFFF && !ctx->capture_map.count(ident->name) &&
            ScriptRuntime::lookup_internal_builtin_id(ctx->origin_module, ident->name) != 0) {
            return "";
        }
    }
    return callee_label(expr);
}

bool Compiler::is_const_binding(const std::string &name) const {
    if (ctx->locals.count(name)) {
        return ctx->const_locals.count(name);
    }
    if (ctx->capture_map.count(name)) {
        return ctx->const_captures.count(name);
    }
    return global_consts.count(name);
}

void Compiler::emit_return() {
    emit_runtime_check_str(current_return_type_, 1, false);
    emit_pop_try(try_depth);
    ctx->emit_op(OpCode::OP_RETURN);
}

void Compiler::emit_const_assignment_error(const std::string &name) {
    emit_load_const_str("TypeError: Assignment to constant variable '" + name + "'");
    ctx->emit_op(OpCode::OP_THROW);
}

// collect all identifier names referenced in an expression tree
void Compiler::collect_idents_expr(const Expr *expr, std::set<std::string> &idents) {
    if (!expr) {
        return;
    }
    switch (expr->kind) {
        case ExprKind::Ident:
            idents.insert(static_cast<const IdentExpr *>(expr)->name);
            return;
        case ExprKind::Binary: {
            const auto *binary = static_cast<const BinaryExpr *>(expr);
            collect_idents_expr(binary->left.get(), idents);
            collect_idents_expr(binary->right.get(), idents);
            return;
        }
        case ExprKind::Unary:
            collect_idents_expr(static_cast<const UnaryExpr *>(expr)->operand.get(), idents);
            return;
        case ExprKind::Call: {
            const auto *call = static_cast<const CallExpr *>(expr);
            collect_idents_expr(call->callee.get(), idents);
            for (const auto &arg : call->args) {
                collect_idents_expr(arg.get(), idents);
            }
            return;
        }
        case ExprKind::Spread:
            collect_idents_expr(static_cast<const SpreadExpr *>(expr)->operand.get(), idents);
            return;
        case ExprKind::Index: {
            const auto *index = static_cast<const IndexExpr *>(expr);
            collect_idents_expr(index->object.get(), idents);
            collect_idents_expr(index->index.get(), idents);
            return;
        }
        case ExprKind::Member:
            collect_idents_expr(static_cast<const MemberExpr *>(expr)->object.get(), idents);
            return;
        case ExprKind::Ternary: {
            const auto *tern = static_cast<const TernaryExpr *>(expr);
            collect_idents_expr(tern->condition.get(), idents);
            collect_idents_expr(tern->true_expr.get(), idents);
            collect_idents_expr(tern->false_expr.get(), idents);
            return;
        }
        case ExprKind::ArrayLiteral:
            for (const auto &e : static_cast<const ArrayLiteralExpr *>(expr)->elements) {
                collect_idents_expr(e.get(), idents);
            }
            return;
        case ExprKind::ObjectLiteral:
            for (const auto &[k, v] : static_cast<const ObjectLiteralExpr *>(expr)->entries) {
                collect_idents_expr(v.get(), idents);
            }
            return;
        case ExprKind::StringInterpolation:
            for (const auto &value : static_cast<const StringInterpolationExpr *>(expr)->exprs) {
                collect_idents_expr(value.get(), idents);
            }
            return;
        case ExprKind::Match: {
            const auto *match = static_cast<const MatchExpr *>(expr);
            collect_idents_expr(match->scrutinee.get(), idents);
            for (const auto &arm : match->arms) {
                const Pattern *pat = arm.pattern.get();
                if (pat != nullptr && pat->pattern_kind == PatternKind::Literal) {
                    collect_idents_expr(static_cast<const LiteralPattern *>(pat)->value.get(), idents);
                }
                collect_idents_expr(arm.body.get(), idents);
            }
            return;
        }
        case ExprKind::New:
            for (const auto &arg : static_cast<const NewExpr *>(expr)->args) {
                collect_idents_expr(arg.get(), idents);
            }
            return;
        case ExprKind::Spawn:
            collect_idents(static_cast<const SpawnExpr *>(expr)->body.get(), idents);
            return;
        // Note: we *do* descend into FunctionExpr to collect transitive captures
        case ExprKind::Function: {
            const auto *fn = static_cast<const FunctionExpr *>(expr);
            for (const auto &param : fn->params) {
                collect_idents_expr(param.default_value.get(), idents);
            }
            if (fn->body) {
                collect_idents(fn->body.get(), idents);
            }
            return;
        }
        default:
            return;
    }
}

// collect all identifier names referenced in a statement tree
void Compiler::collect_idents(const Stmt *stmt, std::set<std::string> &idents) {
    if (!stmt) {
        return;
    }
    switch (stmt->stmt_kind) {
        case StmtKind::Expr:
            collect_idents_expr(static_cast<const ExprStmt *>(stmt)->expr.get(), idents);
            return;
        case StmtKind::VarDecl:
            collect_idents_expr(static_cast<const VarDeclStmt *>(stmt)->initializerExpr.get(), idents);
            return;
        case StmtKind::Assign: {
            const auto *assign = static_cast<const AssignStmt *>(stmt);
            // Include the target variable name as a referenced identifier
            idents.insert(assign->target);
            collect_idents_expr(assign->value.get(), idents);
            return;
        }
        case StmtKind::If: {
            const auto *if_stmt = static_cast<const IfStmt *>(stmt);
            collect_idents_expr(if_stmt->cond.get(), idents);
            collect_idents(if_stmt->then_branch.get(), idents);
            collect_idents(if_stmt->else_branch.get(), idents);
            return;
        }
        case StmtKind::While: {
            const auto *while_stmt = static_cast<const WhileStmt *>(stmt);
            collect_idents_expr(while_stmt->cond.get(), idents);
            collect_idents(while_stmt->body.get(), idents);
            return;
        }
        case StmtKind::For: {
            const auto *for_stmt = static_cast<const ForStmt *>(stmt);
            collect_idents(for_stmt->init.get(), idents);
            collect_idents_expr(for_stmt->cond.get(), idents);
            collect_idents(for_stmt->post.get(), idents);
            collect_idents(for_stmt->body.get(), idents);
            return;
        }
        case StmtKind::Block:
            for (const auto &s : static_cast<const BlockStmt *>(stmt)->stmts) {
                collect_idents(s.get(), idents);
            }
            return;
        case StmtKind::Return:
            collect_idents_expr(static_cast<const ReturnStmt *>(stmt)->value.get(), idents);
            return;
        case StmtKind::IndexAssign: {
            const auto *idx_assign = static_cast<const IndexAssignStmt *>(stmt);
            collect_idents_expr(idx_assign->target.get(), idents);
            collect_idents_expr(idx_assign->value.get(), idents);
            return;
        }
        case StmtKind::ForEach: {
            const auto *foreach_stmt = static_cast<const ForEachStmt *>(stmt);
            collect_idents_expr(foreach_stmt->iterable.get(), idents);
            collect_idents(foreach_stmt->body.get(), idents);
            return;
        }
        case StmtKind::Switch: {
            const auto *switch_stmt = static_cast<const SwitchStmt *>(stmt);
            collect_idents_expr(switch_stmt->value.get(), idents);
            for (const auto &_case : switch_stmt->cases) {
                collect_idents_expr(_case.match.get(), idents);
                collect_idents(_case.body.get(), idents);
            }
            collect_idents(switch_stmt->default_body.get(), idents);
            return;
        }
        default:
            return;
    }
}

void Compiler::collect_bindings(const Stmt *stmt, std::set<std::string> &bindings) {
    if (!stmt) {
        return;
    }
    switch (stmt->stmt_kind) {
        case StmtKind::VarDecl:
            collect_var_decl_names(static_cast<const VarDeclStmt *>(stmt), bindings);
            return;
        case StmtKind::Block:
            for (const auto &child : static_cast<const BlockStmt *>(stmt)->stmts) {
                collect_bindings(child.get(), bindings);
            }
            return;
        case StmtKind::If: {
            const auto *branch = static_cast<const IfStmt *>(stmt);
            collect_bindings(branch->then_branch.get(), bindings);
            collect_bindings(branch->else_branch.get(), bindings);
            return;
        }
        case StmtKind::While:
            collect_bindings(static_cast<const WhileStmt *>(stmt)->body.get(), bindings);
            return;
        case StmtKind::For: {
            const auto *loop = static_cast<const ForStmt *>(stmt);
            collect_bindings(loop->init.get(), bindings);
            collect_bindings(loop->post.get(), bindings);
            collect_bindings(loop->body.get(), bindings);
            return;
        }
        case StmtKind::ForEach: {
            const auto *loop = static_cast<const ForEachStmt *>(stmt);
            bindings.insert(loop->var);
            if (!loop->val_var.empty()) {
                bindings.insert(loop->val_var);
            }
            collect_bindings(loop->body.get(), bindings);
            return;
        }
        case StmtKind::Switch: {
            const auto *switch_stmt = static_cast<const SwitchStmt *>(stmt);
            for (const auto &item : switch_stmt->cases) {
                collect_bindings(item.body.get(), bindings);
            }
            collect_bindings(switch_stmt->default_body.get(), bindings);
            return;
        }
        default:
            return;
    }
}

// returns true whenever the expression is successfully compiled and emits bytecode,
// and false if there's an error, or another state where no emission is performed
uint16_t Compiler::declare_hidden_local() {
    std::string name;
    do {
        name = "__match_tmp_" + std::to_string(hidden_local_counter_++);
    } while (ctx->locals.count(name) || ctx->capture_map.count(name));
    return ctx->declare_local(name);
}

// Test `pat` against the value stored in `value_slot`. On success bindings are
// declared as locals; on failure control jumps to an entry in fail_jumps.
// The stack height is unchanged on both paths.
void Compiler::emit_pattern_match_local(const Pattern *pat, uint16_t value_slot, std::vector<size_t> &fail_jumps) {
    if (!pat) {
        return;
    }
    auto load_value = [&]() { ctx->emit_op_short(OpCode::OP_LOAD_VAR, value_slot); };
    switch (pat->pattern_kind) {
        case PatternKind::Wildcard:
            return;
        case PatternKind::Binding: {
            const auto *bp = static_cast<const BindingPattern *>(pat);
            if (Parser::is_registered_unit_variant(bp->name)) {
                load_value();
                emit_variant_check_jump(OpCode::OP_VARIANT_TAG, bp->name, fail_jumps);
                return;
            }
            uint16_t var_idx = ctx->declare_local(bp->name);
            load_value();
            emit_store_var_pop(var_idx);
            return;
        }
        case PatternKind::Literal: {
            const auto *lp = static_cast<const LiteralPattern *>(pat);
            load_value();
            compile_expr(lp->value.get());
            ctx->emit_op(OpCode::OP_EQ);
            fail_jumps.push_back(ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE));
            return;
        }
        case PatternKind::Variant: {
            const auto *vp = static_cast<const VariantPattern *>(pat);
            load_value();
            emit_variant_check_jump(OpCode::OP_VARIANT_TAG, vp->variant_name, fail_jumps);
            if (!vp->enum_name.empty()) {
                load_value();
                emit_variant_check_jump(OpCode::OP_VARIANT_ENUM, vp->enum_name, fail_jumps);
            }

            if (vp->is_struct_pattern) {
                for (const auto &field_name : vp->named_bindings) {
                    load_value();
                    ctx->emit_op(OpCode::OP_VARIANT_DATA);
                    emit_op_str(OpCode::OP_GET_PROPERTY, field_name);
                    emit_store_var_pop(ctx->declare_local(field_name));
                }
                return;
            }

            for (size_t i = 0; i < vp->fields.size(); i++) {
                const Pattern *sub = vp->fields[i].get();
                if (!sub) {
                    continue;
                }
                load_value();
                ctx->emit_op(OpCode::OP_VARIANT_DATA);
                if (vp->fields.size() > 1) {
                    emit_load_const_int(static_cast<int64_t>(i));
                    ctx->emit_op(OpCode::OP_GET_INDEX);
                }
                // One field value is now on top of the stack.
                if (sub->pattern_kind == PatternKind::Binding) {
                    const auto *bp = static_cast<const BindingPattern *>(sub);
                    if (Parser::is_registered_unit_variant(bp->name)) {
                        // Nested unit variant pattern (e.g. Some(None)).
                        emit_variant_check_jump(OpCode::OP_VARIANT_TAG, bp->name, fail_jumps);
                    } else {
                        emit_store_var_pop(ctx->declare_local(bp->name));
                    }
                } else if (sub->pattern_kind == PatternKind::Literal) {
                    const auto *lp = static_cast<const LiteralPattern *>(sub);
                    compile_expr(lp->value.get());
                    ctx->emit_op(OpCode::OP_EQ);
                    fail_jumps.push_back(ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE));
                } else if (sub->pattern_kind == PatternKind::Variant) {
                    uint16_t hidden = declare_hidden_local();
                    emit_store_var_pop(hidden);
                    emit_pattern_match_local(sub, hidden, fail_jumps);
                } else {
                    ctx->emit_op(OpCode::OP_POP);
                }
            }
            return;
        }
        default:
            return;
    }
}

void Compiler::compile_expr(const Expr *expr) {
    if (!expr) {
        return;
    }

    switch (expr->kind) {
        case ExprKind::Number: {
            const auto *num = static_cast<const NumberExpr *>(expr);
            if (num->is_float) {
                ctx->emit_op_short(OpCode::OP_LOAD_CONST, ctx->add_constant(Constant::make_float(num->f)));
            } else if (num->i == 0) {
                ctx->emit_op(OpCode::OP_LOAD_ZERO);
            } else if (num->i == 1) {
                ctx->emit_op(OpCode::OP_LOAD_ONE);
            } else {
                emit_load_const_int(num->i);
            }
            return;
        }
        case ExprKind::String:
            emit_load_const_str(static_cast<const StringExpr *>(expr)->value);
            return;
        case ExprKind::Bool:
            ctx->emit_op(static_cast<const BoolExpr *>(expr)->value ? OpCode::OP_LOAD_TRUE : OpCode::OP_LOAD_FALSE);
            return;
        case ExprKind::Null:
            ctx->emit_op(OpCode::OP_LOAD_NONE);
            return;
        case ExprKind::Regex: {
            const auto *re = static_cast<const RegexLiteralExpr *>(expr);
            ctx->emit_op(OpCode::OP_MAKE_REGEX);
            ctx->emit_short(static_cast<uint16_t>(chunk->add_string(re->pattern)));
            ctx->emit_short(static_cast<uint16_t>(chunk->add_string(re->flags)));
            return;
        }
        case ExprKind::Ident: {
            const auto *var = static_cast<const IdentExpr *>(expr);
            // Parser-made ref to an internal builtin (FFI library load). Load by id.
            if (var->internal_builtin_id != 0) {
                ctx->emit_op_short(OpCode::OP_LOAD_BUILTIN, var->internal_builtin_id);
                return;
            }
            uint16_t idx = ctx->resolve_local(var->name);
            if (idx != 0xFFFF) {
                ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx);
                return;
            }
            auto cap_it = ctx->capture_map.find(var->name);
            if (cap_it != ctx->capture_map.end()) {
                ctx->emit_op_short(OpCode::OP_LOAD_CAPTURE, cap_it->second);
                return;
            }
            // Module-scoped internal builtin, only resolvable while compiling the embedded stdlib module that owns it
            if (ctx->origin_module != ModuleOrigin::None) {
                uint16_t builtin_id = ScriptRuntime::lookup_internal_builtin_id(ctx->origin_module, var->name);
                if (builtin_id != 0) {
                    ctx->emit_op_short(OpCode::OP_LOAD_BUILTIN, builtin_id);
                    return;
                }
            }
            if (var->name.find("::") != std::string::npos && Parser::is_registered_unit_variant(var->name)) {
                // Scoped unit variants are values: OS::Windows compiles to a
                // zero-argument construction of that variant.
                emit_op_str(OpCode::OP_LOAD_GLOBAL, var->name);
                ctx->emit_op_byte(OpCode::OP_CALL, 0);
                ctx->emit_short(static_cast<uint16_t>(chunk->add_string(var->name)));
                return;
            }
            if (Parser::get_registered_type(var->name) || Parser::is_registered_class(var->name)) {
                // registered type names resolve at compile time to a string constant
                // so precompiled .naric files work without needing the parser's type registry at runtime.
                emit_load_const_str(var->name);
            } else {
                emit_op_str(OpCode::OP_LOAD_GLOBAL, var->name);
            }
            return;
        }
        case ExprKind::Binary: {
            const auto *bin = static_cast<const BinaryExpr *>(expr);
            // short-circuit operators need special codegen
            if (bin->op == "&&" || bin->op == "||") {
                const bool is_and = (bin->op == "&&");
                compile_expr(bin->left.get());
                size_t short_jump = ctx->emit_jump(is_and ? OpCode::OP_JUMP_IF_FALSE : OpCode::OP_JUMP_IF_TRUE);
                compile_expr(bin->right.get());
                ctx->emit_op(OpCode::OP_NOT);
                ctx->emit_op(OpCode::OP_NOT);
                size_t end_jump = ctx->emit_jump(OpCode::OP_JUMP);
                ctx->patch_jump(short_jump);
                ctx->emit_op(is_and ? OpCode::OP_LOAD_FALSE : OpCode::OP_LOAD_TRUE);
                ctx->patch_jump(end_jump);
                return;
            }
            if (bin->op == "??") {
                compile_expr(bin->left.get());
                ctx->emit_op(OpCode::OP_DUP);
                size_t none_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_NONE);
                size_t end_jump = ctx->emit_jump(OpCode::OP_JUMP);
                ctx->patch_jump(none_jump);
                ctx->emit_op(OpCode::OP_POP);
                compile_expr(bin->right.get());
                ctx->patch_jump(end_jump);
                return;
            }
            compile_expr(bin->left.get());
            compile_expr(bin->right.get());
            static constexpr std::pair<const char *, OpCode> kBinOps[] = {
                {"+", OpCode::OP_ADD},     {"-", OpCode::OP_SUB},     {"*", OpCode::OP_MUL},    {"/", OpCode::OP_DIV},         {"%", OpCode::OP_MOD},
                {"**", OpCode::OP_POW},    {"&", OpCode::OP_BIT_AND}, {"|", OpCode::OP_BIT_OR}, {"^", OpCode::OP_BIT_XOR},     {"<<", OpCode::OP_LSHIFT},
                {">>", OpCode::OP_RSHIFT}, {"==", OpCode::OP_EQ},     {"!=", OpCode::OP_NE},    {"===", OpCode::OP_STRICT_EQ}, {"!==", OpCode::OP_STRICT_NE},
                {"<", OpCode::OP_LT},      {"<=", OpCode::OP_LE},     {">", OpCode::OP_GT},     {">=", OpCode::OP_GE},
            };
            for (const auto &[sym, op] : kBinOps) {
                if (bin->op == sym) {
                    ctx->emit_op(op);
                    return;
                }
            }
            fprintf(stderr, "unhandled binary op: %s\n", bin->op.c_str());
            return;
        }
        case ExprKind::Unary: {
            const auto *unary = static_cast<const UnaryExpr *>(expr);
            if (unary->op == "propagate") {
                // Evaluate once. Keep the original Result for the early return,
                // even when this is nested inside an expression with pending values.
                compile_expr(unary->operand.get());
                emit_variant_eq(OpCode::OP_VARIANT_ENUM, "Result", true);
                size_t invalid_enum = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
                emit_variant_eq(OpCode::OP_VARIANT_TAG, "Ok", true);
                size_t success = ctx->emit_jump(OpCode::OP_JUMP_IF_TRUE);
                emit_variant_eq(OpCode::OP_VARIANT_TAG, "Err", true);
                size_t invalid_variant = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
                emit_return();

                ctx->patch_jump(invalid_enum);
                ctx->patch_jump(invalid_variant);
                emit_load_const_str("TypeError: postfix '?' requires a Result (Ok or Err)");
                ctx->emit_op(OpCode::OP_THROW);

                ctx->patch_jump(success);
                ctx->emit_op(OpCode::OP_VARIANT_DATA);
                return;
            }
            if (is_one_of(unary->op, {"++", "--", "post++", "post--"})) {
                auto *ident = (unary->operand && unary->operand->kind == ExprKind::Ident) ? static_cast<const IdentExpr *>(unary->operand.get()) : nullptr;
                if (!ident) {
                    fprintf(stderr, "increment/decrement requires a variable\n");
                    return;
                }
                if (is_const_binding(ident->name)) {
                    emit_const_assignment_error(ident->name);
                    return;
                }
                bool is_increment = is_one_of(unary->op, {"++", "post++"});
                bool is_postfix = is_one_of(unary->op, {"post++", "post--"});
                uint16_t local_idx = ctx->resolve_local(ident->name);
                bool is_local = (local_idx != 0xFFFF);
                auto cap_it = ctx->capture_map.find(ident->name);
                bool is_capture = !is_local && cap_it != ctx->capture_map.end();
                uint16_t global_idx = (!is_local && !is_capture) ? static_cast<uint16_t>(chunk->add_string(ident->name)) : 0;

                if (is_local) {
                    ctx->emit_op_short(OpCode::OP_LOAD_VAR, local_idx);
                } else if (is_capture) {
                    ctx->emit_op_short(OpCode::OP_LOAD_CAPTURE, cap_it->second);
                } else {
                    ctx->emit_op_short(OpCode::OP_LOAD_GLOBAL, global_idx);
                }
                if (is_postfix) {
                    ctx->emit_op(OpCode::OP_DUP);
                }
                emit_load_const_int(1);
                ctx->emit_op(is_increment ? OpCode::OP_ADD : OpCode::OP_SUB);
                if (is_local) {
                    ctx->emit_op_short(OpCode::OP_STORE_VAR, local_idx);
                } else if (is_capture) {
                    ctx->emit_op_short(OpCode::OP_STORE_CAPTURE, cap_it->second);
                } else {
                    ctx->emit_op_short(OpCode::OP_STORE_GLOBAL, global_idx);
                }
                if (is_postfix) {
                    ctx->emit_op(OpCode::OP_POP);
                }
                return;
            }
            compile_expr(unary->operand.get());
            if (unary->op == "-" || unary->op == "neg") {
                ctx->emit_op(OpCode::OP_NEG);
            } else if (unary->op == "!") {
                ctx->emit_op(OpCode::OP_NOT);
            } else if (unary->op == "~") {
                ctx->emit_op(OpCode::OP_BIT_NOT);
            } else {
                fprintf(stderr, "unhandled unary op: %s\n", unary->op.c_str());
            }
            return;
        }
        case ExprKind::ArrayLiteral: {
            const auto *arr = static_cast<const ArrayLiteralExpr *>(expr);
            if (arr->has_spread) {
                emit_spread_array_elements(arr->elements);
            } else {
                if (arr->elements.size() > 0xFFFF) {
                    fprintf(stderr, "error: array literal too large (max 65535 elements)\n");
                    return;
                }
                for (const auto &elem : arr->elements) {
                    compile_expr(elem.get());
                }
                ctx->emit_op_short(OpCode::OP_MAKE_ARRAY, static_cast<uint16_t>(arr->elements.size()));
            }
            return;
        }
        case ExprKind::ObjectLiteral: {
            const auto *obj = static_cast<const ObjectLiteralExpr *>(expr);
            if (obj->has_spread) {
                ctx->emit_op_short(OpCode::OP_MAKE_OBJECT, 0);
                for (const auto &[key, value] : obj->entries) {
                    if (key.empty()) {
                        compile_expr(value.get());
                        ctx->emit_op(OpCode::OP_OBJECT_SPREAD);
                    } else {
                        emit_lambda_with_hint(key, value.get());
                        emit_op_str(OpCode::OP_OBJECT_SET, key);
                    }
                }
            } else {
                if (obj->entries.size() > 0xFFFF) {
                    fprintf(stderr, "error: object literal too large (max 65535 entries)\n");
                    return;
                }
                for (const auto &[key, value] : obj->entries) {
                    emit_load_const_str(key);
                    emit_lambda_with_hint(key, value.get());
                }
                ctx->emit_op_short(OpCode::OP_MAKE_OBJECT, static_cast<uint16_t>(obj->entries.size()));
            }
            return;
        }
        case ExprKind::Index: {
            const auto *idx = static_cast<const IndexExpr *>(expr);
            compile_expr(idx->object.get());
            emit_optional_chain(idx->optional, [&]() {
                compile_expr(idx->index.get());
                ctx->emit_op(OpCode::OP_GET_INDEX);
            });
            return;
        }
        case ExprKind::Member: {
            const auto *member = static_cast<const MemberExpr *>(expr);
            compile_expr(member->object.get());
            emit_optional_chain(member->optional, [&]() { emit_op_str(OpCode::OP_GET_PROPERTY, member->member); });
            return;
        }
        case ExprKind::Call: {
            const auto *call = static_cast<const CallExpr *>(expr);
            auto *callee = (call->callee && call->callee->kind == ExprKind::Ident) ? static_cast<const IdentExpr *>(call->callee.get()) : nullptr;
            if (callee && callee->name.find("::") != std::string::npos && !call->has_spread && !call->optional && call->args.empty() &&
                Parser::is_registered_unit_variant(callee->name)) {
                // Accept OS::Windows() as well as the value form OS::Windows.
                compile_expr(call->callee.get());
                return;
            }
            if (call->has_spread) {
                compile_expr(call->callee.get());
                // A single spread operand is already the argument array expected
                // by OP_CALL_SPREAD, so avoid copying it into a temporary array.
                if (call->args.size() == 1 && call->args[0] && call->args[0]->kind == ExprKind::Spread) {
                    compile_expr(static_cast<const SpreadExpr *>(call->args[0].get())->operand.get());
                } else {
                    emit_spread_array_elements(call->args);
                }
                emit_op_str(OpCode::OP_CALL_SPREAD, callee_label_for(call->callee.get()));
                return;
            }
            // All member calls go through OP_CALL_METHOD so that type checking
            // can happen at runtime before any builtin is invoked.
            if (call->callee && call->callee->kind == ExprKind::Member) {
                const auto *member = static_cast<const MemberExpr *>(call->callee.get());
                compile_expr(member->object.get());
                for (const auto &arg : call->args) {
                    compile_expr(arg.get());
                }
                emit_op_str_byte(OpCode::OP_CALL_METHOD, member->member, static_cast<uint8_t>(call->args.size()));
                return;
            }
            compile_expr(call->callee.get());
            emit_optional_chain(call->optional, [&]() {
                for (const auto &arg : call->args) {
                    compile_expr(arg.get());
                }
                ctx->emit_op_byte(OpCode::OP_CALL, static_cast<uint8_t>(call->args.size()));
                ctx->emit_short(static_cast<uint16_t>(chunk->add_string(callee_label_for(call->callee.get()))));
            });
            return;
        }
        case ExprKind::Function: {
            const auto *func_expr = static_cast<const FunctionExpr *>(expr);
            std::string name_hint = std::move(lambda_name_hint);
            lambda_name_hint.clear();
            std::string ret_type = func_expr->return_type ? runtime_type_string(func_expr->return_type.get()) : "";
            compile_closure(
                "<lambda>",
                "<lambda_",
                name_hint,
                func_expr->origin_module,
                func_expr->filename,
                &func_expr->params,
                func_expr->body.get(),
                ret_type,
                "Error: closure captures too many variables (max 65535)\n"
            );
            return;
        }
        case ExprKind::Ternary: {
            const auto *ternary = static_cast<const TernaryExpr *>(expr);
            compile_expr(ternary->condition.get());
            size_t else_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
            compile_expr(ternary->true_expr.get());
            size_t end_jump = ctx->emit_jump(OpCode::OP_JUMP);
            ctx->patch_jump(else_jump);
            compile_expr(ternary->false_expr.get());
            ctx->patch_jump(end_jump);
            return;
        }
        case ExprKind::StringInterpolation: {
            const auto *interp = static_cast<const StringInterpolationExpr *>(expr);
            bool has_value = false;
            for (size_t i = 0; i < interp->parts.size(); ++i) {
                if (!interp->parts[i].empty() || !has_value) {
                    emit_load_const_str(interp->parts[i]);
                    if (has_value) {
                        ctx->emit_op(OpCode::OP_STR_CONCAT);
                    }
                    has_value = true;
                }
                if (i < interp->expr_sources.size()) {
                    const nari::Expr *frag_expr = nullptr;
                    FuncList fallback_funcs;
                    if (i < interp->exprs.size() && interp->exprs[i]) {
                        frag_expr = interp->exprs[i].get();
                    } else {
                        fallback_funcs = Parser::parse_program_from_source(interp->expr_sources[i]);
                        if (fallback_funcs.size() >= 2 && fallback_funcs[1] && fallback_funcs[1]->body && !fallback_funcs[1]->body->stmts.empty()) {
                            auto *first_stmt = fallback_funcs[1]->body->stmts[0].get();
                            if (first_stmt && first_stmt->stmt_kind == StmtKind::Expr) {
                                frag_expr = static_cast<nari::ExprStmt *>(first_stmt)->expr.get();
                            }
                        }
                    }
                    if (frag_expr) {
                        compile_expr(frag_expr);
                        uint32_t spec_idx =
                            (i < interp->format_specs.size() && !interp->format_specs[i].empty()) ? chunk->add_string(interp->format_specs[i]) : 0xFFFF;
                        ctx->emit_op_short(OpCode::OP_FORMAT_VALUE, static_cast<uint16_t>(spec_idx));
                        if (has_value) {
                            ctx->emit_op(OpCode::OP_STR_CONCAT);
                        } else {
                            has_value = true;
                        }
                    }
                }
            }
            if (!has_value) {
                emit_load_const_str("");
            }
            return;
        }
        case ExprKind::Match: {
            const auto *match = static_cast<const MatchExpr *>(expr);
            compile_expr(match->scrutinee.get());
            uint16_t scrutinee_slot = declare_hidden_local();
            emit_store_var_pop(scrutinee_slot);

            std::vector<size_t> end_jumps;
            for (const auto &arm : match->arms) {
                if (!arm.pattern) {
                    continue;
                }
                ctx->push_scope();
                std::vector<size_t> arm_fail_jumps;
                emit_pattern_match_local(arm.pattern.get(), scrutinee_slot, arm_fail_jumps);
                compile_expr(arm.body.get());
                ctx->pop_scope();
                end_jumps.push_back(ctx->emit_jump(OpCode::OP_JUMP));
                for (size_t fj : arm_fail_jumps) {
                    ctx->patch_jump(fj);
                }
            }
            ctx->emit_op(OpCode::OP_LOAD_NONE);
            for (size_t j : end_jumps) {
                ctx->patch_jump(j);
            }
            return;
        }
        case ExprKind::New: {
            const auto *new_expr = static_cast<const NewExpr *>(expr);
            for (const auto &arg : new_expr->args) {
                compile_expr(arg.get());
            }
            emit_op_str_byte(OpCode::OP_NEW_INSTANCE, new_expr->class_name, static_cast<uint8_t>(new_expr->args.size()));
            return;
        }
        case ExprKind::This:
            ctx->emit_op(OpCode::OP_LOAD_THIS);
            return;
        case ExprKind::Spawn: {
            const auto *spawn_expr = static_cast<const SpawnExpr *>(expr);
            if (!spawn_expr->body) {
                ctx->emit_op(OpCode::OP_LOAD_NONE);
                return;
            }
            ModuleOrigin origin = ctx ? ctx->origin_module : ModuleOrigin::None;
            compile_closure(
                "<spawn>", "<spawn_", "", origin, spawn_expr->filename, nullptr, spawn_expr->body.get(), "", "spawn captures too many variables! (max 65535)\n"
            );
            ctx->emit_op(OpCode::OP_SPAWN);
            return;
        }
        default:
            fprintf(stderr, "unhandled expression type! expr number: %d @ %s:%d\n", static_cast<int>(expr->kind), expr->filename.c_str(), expr->line);
            return;
    }
}

void Compiler::compile_closure(
    const char *base_name,
    const char *name_prefix,
    const std::string &trace_name,
    ModuleOrigin origin_module,
    const std::string &source_file,
    const std::vector<Param> *params,
    const Stmt *body,
    const std::string &return_type,
    const char *too_many_caps_msg
) {
    FunctionMeta meta;
    meta.name = base_name;
    meta.trace_name = trace_name;
    meta.origin_module = static_cast<uint8_t>(origin_module);
    meta.source_file = source_file;
    meta.param_count = static_cast<uint8_t>(params ? params->size() : 0);
    meta.capture_count = 0;
    meta.is_lambda = true;

    // collect identifiers used in the body to detect captures
    CompilerContext closure_ctx(&meta, chunk);
    closure_ctx.origin_module = origin_module;
    CompilerContext *saved = ctx;
    CompilerContext *saved_parent = parent_ctx;
    parent_ctx = saved;
    ctx = &closure_ctx;
    bool saved_main_scope = is_main_scope;
    auto saved_loop_stack = std::move(loop_stack);
    int saved_try_depth = try_depth;
    loop_stack.clear();
    try_depth = 0;
    is_main_scope = false;
    std::vector<std::string> captures;
    if (saved) {
        std::set<std::string> body_idents;
        if (params) {
            for (const auto &param : *params) {
                collect_idents_expr(param.default_value.get(), body_idents);
            }
        }
        collect_idents(body, body_idents);

        for (const auto &name : body_idents) {
            if (params) {
                bool is_param = false;
                for (const auto &param : *params) {
                    if (param.name == name) {
                        is_param = true;
                        break;
                    }
                }
                if (is_param) {
                    continue;
                }
            }
            if (saved->resolve_local(name) != 0xFFFF || saved->capture_map.find(name) != saved->capture_map.end()) {
                captures.push_back(name);
            }
        }
    }

    // Register captures in capture_map (NOT as locals)
    for (size_t i = 0; i < captures.size(); i++) {
        ctx->capture_map[captures[i]] = static_cast<uint16_t>(i);
        if (saved->const_locals.count(captures[i]) || saved->const_captures.count(captures[i])) {
            ctx->const_captures.insert(captures[i]);
        }
    }
    if (captures.size() > UINT16_MAX) {
        fprintf(stderr, "%s", too_many_caps_msg);
        ctx = saved;
        parent_ctx = saved_parent;
        is_main_scope = saved_main_scope;
        loop_stack = std::move(saved_loop_stack);
        try_depth = saved_try_depth;
        failed = true;
        return;
    }
    meta.capture_count = static_cast<uint16_t>(captures.size());

    std::string saved_return_type = current_return_type_;
    current_return_type_ = return_type;

    if (params) {
        for (size_t i = 0; i < params->size(); ++i) {
            const auto &param = (*params)[i];
            ctx->declare_local(param.name);
            ctx->lexical_bindings.insert(param.name);
            if (param.is_rest) {
                meta.rest_param_index = static_cast<int8_t>(i);
            }
        }
    }
    collect_bindings(body, ctx->lexical_bindings);

    if (params) {
        emit_default_param_init(*params, false);
    }

    if (body) {
        compile_stmt(body);
    }
    ctx->emit_op(OpCode::OP_LOAD_NONE);
    ctx->emit_op(OpCode::OP_RETURN);
    meta.var_names = closure_ctx.local_names;

    current_return_type_ = saved_return_type;
    ctx = saved;
    parent_ctx = saved_parent;
    is_main_scope = saved_main_scope;
    loop_stack = std::move(saved_loop_stack);
    try_depth = saved_try_depth;

    uint32_t func_idx = static_cast<uint32_t>(chunk->functions.size());
    std::string closure_name = std::string(name_prefix) + std::to_string(func_idx) + ">";
    meta.name = closure_name;
    chunk->functions.push_back(std::move(meta));

    if (!captures.empty()) {
        ctx->emit_op(OpCode::OP_MAKE_CLOSURE);
        ctx->emit_short(static_cast<uint16_t>(func_idx));
        ctx->emit_short(static_cast<uint16_t>(captures.size()));
        for (const auto &cap : captures) {
            // a parent local shadows a parent capture of the same name
            uint16_t parent_idx = saved->resolve_local(cap);
            auto parent_cap = saved->capture_map.find(cap);
            if (parent_idx != 0xFFFF) {
                ctx->emit_byte(0); // source: parent local
                ctx->emit_short(parent_idx);
                saved->note_local_captured(parent_idx);
            } else if (parent_cap != saved->capture_map.end()) {
                ctx->emit_byte(1); // source: parent capture
                ctx->emit_short(parent_cap->second);
            } else {
                ctx->emit_byte(2); // source: global
                uint32_t str_idx = chunk->add_string(cap);
                ctx->emit_short(static_cast<uint16_t>(str_idx));
            }
        }
    } else {
        uint32_t str_idx = chunk->add_string(closure_name);
        ctx->emit_op_short(OpCode::OP_LOAD_GLOBAL, static_cast<uint16_t>(str_idx));
    }
}

void Compiler::compile_stmt(const Stmt *stmt) {
    if (!stmt) {
        return;
    }

    if (stmt->line > 0) {
        ctx->emit_line(stmt->line);
    }

    switch (stmt->stmt_kind) {
        case StmtKind::Expr:
            compile_expr(static_cast<const ExprStmt *>(stmt)->expr.get());
            ctx->emit_op(OpCode::OP_POP);
            return;

        case StmtKind::VarDecl: {
            const auto *var_decl = static_cast<const VarDeclStmt *>(stmt);
            if (var_decl->destructure_kind == DestructureKind::Array || var_decl->destructure_kind == DestructureKind::Object) {
                if (var_decl->initializerExpr) {
                    compile_expr(var_decl->initializerExpr.get());
                } else {
                    ctx->emit_op(OpCode::OP_LOAD_NONE);
                }
                auto bind_local = [&](const std::string &var_name) {
                    uint16_t local_idx = ctx->declare_local(var_name);
                    if (var_decl->is_const) {
                        ctx->const_locals.insert(var_name);
                    }
                    emit_store_var_pop(local_idx);
                };
                if (var_decl->destructure_kind == DestructureKind::Array) {
                    for (size_t i = 0; i < var_decl->array_names.size(); i++) {
                        ctx->emit_op(OpCode::OP_DUP);
                        emit_load_const_int(static_cast<int64_t>(i));
                        ctx->emit_op(OpCode::OP_GET_INDEX);
                        bind_local(var_decl->array_names[i]);
                    }
                } else {
                    for (const auto &[key, var_name] : var_decl->object_bindings) {
                        ctx->emit_op(OpCode::OP_DUP);
                        emit_op_str(OpCode::OP_GET_PROPERTY, key);
                        bind_local(var_name);
                    }
                }
                ctx->emit_op(OpCode::OP_POP);
                return;
            }

            auto emit_init = [&]() {
                if (var_decl->initializerExpr) {
                    emit_lambda_with_hint(var_decl->name, var_decl->initializerExpr.get());
                    emit_runtime_check(var_decl->type.get(), 2, false);
                } else {
                    ctx->emit_op(OpCode::OP_LOAD_NONE);
                }
            };
            if (var_decl->is_global) {
                emit_init();
                uint16_t str_idx = static_cast<uint16_t>(chunk->add_string(var_decl->name));
                ctx->emit_op_short(OpCode::OP_STORE_GLOBAL, str_idx);
                ctx->emit_op(OpCode::OP_POP);
                uint16_t idx = ctx->declare_local(var_decl->name);
                if (var_decl->is_const) {
                    ctx->const_locals.insert(var_decl->name);
                    global_consts.insert(var_decl->name);
                }
                ctx->emit_op_short(OpCode::OP_LOAD_GLOBAL, str_idx);
                emit_store_var_pop(idx);
            } else {
                // pre-declare the local so closures in the initializer can capture it
                uint16_t idx = ctx->declare_local(var_decl->name);
                if (var_decl->is_const) {
                    ctx->const_locals.insert(var_decl->name);
                    if (is_main_scope) {
                        global_consts.insert(var_decl->name);
                    }
                }
                emit_init();
                ctx->emit_op_short(OpCode::OP_STORE_VAR, idx);
                // in main scope, also store as global so named functions can access it
                emit_local_global_sync(var_decl->name, idx);
                ctx->emit_op(OpCode::OP_POP);
            }
            return;
        }

        case StmtKind::If: {
            const auto *if_stmt = static_cast<const IfStmt *>(stmt);
            compile_expr(if_stmt->cond.get());
            size_t else_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
            compile_stmt(if_stmt->then_branch.get());
            if (if_stmt->else_branch) {
                size_t end_jump = ctx->emit_jump(OpCode::OP_JUMP);
                ctx->patch_jump(else_jump);
                compile_stmt(if_stmt->else_branch.get());
                ctx->patch_jump(end_jump);
            } else {
                ctx->patch_jump(else_jump);
            }
            return;
        }

        case StmtKind::While: {
            const auto *while_stmt = static_cast<const WhileStmt *>(stmt);
            size_t loop_start = ctx->function->code.size();
            uint16_t loop_slot_watermark = ctx->local_count;
            loop_stack.push_back(LoopInfo());
            loop_stack.back().continue_target = LoopInfo::kContinueForward;
            loop_stack.back().outer_try_depth = this->try_depth;
            compile_expr(while_stmt->cond.get());
            size_t exit_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
            compile_stmt(while_stmt->body.get());
            finish_loop(loop_start, loop_slot_watermark, true, exit_jump);
            return;
        }

        case StmtKind::Block: {
            const auto *block = static_cast<const BlockStmt *>(stmt);
            ctx->push_scope();
            for (const auto &s : block->stmts) {
                compile_stmt(s.get());
            }
            ctx->pop_scope();
            return;
        }

        case StmtKind::Assign: {
            const auto *assign = static_cast<const AssignStmt *>(stmt);
            if (is_const_binding(assign->target)) {
                emit_const_assignment_error(assign->target);
                return;
            }
            emit_lambda_with_hint(assign->target, assign->value.get());
            if (assign->runtime_check_type) {
                emit_runtime_check(assign->runtime_check_type.get(), 2);
            }
            // Locals shadow captures (see IdentExpr handling above).
            uint16_t idx = ctx->resolve_local(assign->target);
            if (idx != 0xFFFF) {
                ctx->emit_op_short(OpCode::OP_STORE_VAR, idx);
                emit_local_global_sync(assign->target, idx);
            } else if (auto cap_it = ctx->capture_map.find(assign->target); cap_it != ctx->capture_map.end()) {
                ctx->emit_op_short(OpCode::OP_STORE_CAPTURE, cap_it->second);
            } else {
                emit_op_str(OpCode::OP_STORE_GLOBAL, assign->target);
            }
            ctx->emit_op(OpCode::OP_POP);
            return;
        }

        case StmtKind::IndexAssign: {
            const auto *idx_assign = static_cast<const IndexAssignStmt *>(stmt);
            if (!idx_assign->target) {
                return;
            }
            if (idx_assign->target->kind == ExprKind::Member) {
                const auto *member = static_cast<const MemberExpr *>(idx_assign->target.get());
                compile_expr(member->object.get());
                compile_expr(idx_assign->value.get());
                if (idx_assign->runtime_check_type) {
                    emit_runtime_check(idx_assign->runtime_check_type.get(), 2);
                }
                emit_op_str(OpCode::OP_SET_PROPERTY, member->member);
                ctx->emit_op(OpCode::OP_POP);
            } else if (idx_assign->target->kind == ExprKind::Index) {
                const auto *index = static_cast<const IndexExpr *>(idx_assign->target.get());
                compile_expr(index->object.get());
                compile_expr(index->index.get());
                compile_expr(idx_assign->value.get());
                if (idx_assign->runtime_check_type) {
                    emit_runtime_check(idx_assign->runtime_check_type.get(), 2);
                }
                ctx->emit_op(OpCode::OP_SET_INDEX);
                ctx->emit_op(OpCode::OP_POP);
            }
            return;
        }

        case StmtKind::Return: {
            const auto *ret = static_cast<const ReturnStmt *>(stmt);
            if (ret->value) {
                // tail-call self-recursion -> OP_SELF_TAIL_CALL
                if (this->try_depth == 0 && ctx->function->rest_param_index < 0 && ret->value->kind == ExprKind::Call) {
                    const auto *tcall = static_cast<const CallExpr *>(ret->value.get());
                    if (!tcall->has_spread && !tcall->optional && tcall->callee && tcall->callee->kind == ExprKind::Ident) {
                        const auto *ident = static_cast<const IdentExpr *>(tcall->callee.get());
                        if (ident->name == ctx->function->name && !ctx->function->name.empty() && ctx->function->name[0] != '<' &&
                            ctx->resolve_local(ident->name) == 0xFFFF && ctx->capture_map.find(ident->name) == ctx->capture_map.end() &&
                            tcall->args.size() <= 255) {
                            for (const auto &arg : tcall->args) {
                                compile_expr(arg.get());
                            }
                            emit_close_upvalues_for_loop(0);
                            ctx->emit_op_byte(OpCode::OP_SELF_TAIL_CALL, static_cast<uint8_t>(tcall->args.size()));
                            return;
                        }
                    }
                }
                compile_expr(ret->value.get());
            } else {
                ctx->emit_op(OpCode::OP_LOAD_NONE);
            }
            emit_return();
            return;
        }

        case StmtKind::For: {
            const auto *for_stmt = static_cast<const ForStmt *>(stmt);
            uint16_t loop_slot_watermark = ctx->local_count;
            if (for_stmt->init) {
                compile_stmt(for_stmt->init.get());
            }
            size_t loop_start = ctx->function->code.size();
            size_t exit_jump = 0;
            bool has_cond = false;
            if (for_stmt->cond) {
                compile_expr(for_stmt->cond.get());
                exit_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
                has_cond = true;
            }
            loop_stack.push_back(LoopInfo());
            loop_stack.back().outer_try_depth = this->try_depth;
            loop_stack.back().continue_target = LoopInfo::kContinueForward;
            compile_stmt(for_stmt->body.get());
            finish_loop(loop_start, loop_slot_watermark, has_cond, exit_jump, for_stmt->post.get());
            return;
        }

        case StmtKind::ForEach: {
            const auto *foreach_stmt = static_cast<const ForEachStmt *>(stmt);
            bool is_kv = !foreach_stmt->val_var.empty();
            if (!is_kv) {
                static uint32_t forin_seq = 0;
                uint32_t seq = forin_seq++;
                uint16_t arr_idx = ctx->declare_local("$forin_arr$" + std::to_string(seq));
                uint16_t idx_idx = ctx->declare_local("$forin_idx$" + std::to_string(seq));
                uint16_t var_idx = ctx->declare_local(foreach_stmt->var);
                uint16_t length_str = static_cast<uint16_t>(ctx->chunk->add_string("length"));

                compile_expr(foreach_stmt->iterable.get());
                ctx->emit_op(OpCode::OP_ITER_ARRAY);
                emit_store_var_pop(arr_idx);

                ctx->emit_op(OpCode::OP_LOAD_ONE);
                ctx->emit_op(OpCode::OP_NEG);
                emit_store_var_pop(idx_idx);

                uint16_t loop_slot_watermark = var_idx;
                loop_stack.push_back(LoopInfo());
                loop_stack.back().outer_try_depth = this->try_depth;
                size_t loop_start = ctx->function->code.size();
                loop_stack.back().continue_target = LoopInfo::kContinueForward;

                ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx_idx);
                ctx->emit_op(OpCode::OP_LOAD_ONE);
                ctx->emit_op(OpCode::OP_ADD);
                emit_store_var_pop(idx_idx);

                ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx_idx);
                ctx->emit_op_short(OpCode::OP_LOAD_VAR, arr_idx);
                ctx->emit_op_short(OpCode::OP_GET_PROPERTY, length_str);
                ctx->emit_op(OpCode::OP_LT);
                size_t exit_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);

                ctx->emit_op_short(OpCode::OP_LOAD_VAR, arr_idx);
                ctx->emit_op_short(OpCode::OP_LOAD_VAR, idx_idx);
                ctx->emit_op(OpCode::OP_GET_INDEX);
                emit_store_var_pop(var_idx);

                compile_stmt(foreach_stmt->body.get());
                finish_loop(loop_start, loop_slot_watermark, true, exit_jump);
                return;
            }

            compile_expr(foreach_stmt->iterable.get());
            ctx->emit_op(OpCode::OP_MAKE_ITERATOR_KV);
            uint16_t var_idx = ctx->declare_local(foreach_stmt->var);
            uint16_t val_idx = ctx->declare_local(foreach_stmt->val_var);
            uint16_t loop_slot_watermark = var_idx;
            loop_stack.push_back(LoopInfo());
            loop_stack.back().outer_try_depth = this->try_depth;
            size_t loop_start = ctx->function->code.size();
            loop_stack.back().continue_target = LoopInfo::kContinueForward;
            ctx->emit_op(OpCode::OP_ITER_NEXT_KV);
            size_t exit_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
            emit_store_var_pop(val_idx);
            emit_store_var_pop(var_idx);
            compile_stmt(foreach_stmt->body.get());
            finish_loop(loop_start, loop_slot_watermark, true, exit_jump, nullptr, true);
            return;
        }

        case StmtKind::Break:
            if (!loop_stack.empty()) {
                emit_pop_try(this->try_depth - loop_stack.back().outer_try_depth);
                loop_stack.back().break_patches.push_back(ctx->emit_jump(OpCode::OP_JUMP));
            }
            return;

        case StmtKind::Continue:
            for (auto it = loop_stack.rbegin(); it != loop_stack.rend(); ++it) {
                if (it->is_switch) {
                    continue;
                }
                emit_pop_try(this->try_depth - it->outer_try_depth);
                if (it->continue_target == LoopInfo::kContinueForward) {
                    it->continue_patches.push_back(ctx->emit_jump(OpCode::OP_JUMP));
                } else {
                    emit_jump_back(it->continue_target);
                }
                break;
            }
            return;

        case StmtKind::Switch: {
            const auto *switch_stmt = static_cast<const SwitchStmt *>(stmt);
            compile_expr(switch_stmt->value.get());
            LoopInfo switch_info;
            switch_info.is_switch = true;
            switch_info.outer_try_depth = this->try_depth;
            loop_stack.push_back(std::move(switch_info));
            std::vector<size_t> end_jumps;
            for (const auto &_case : switch_stmt->cases) {
                ctx->emit_op(OpCode::OP_DUP);
                compile_expr(_case.match.get());
                ctx->emit_op(OpCode::OP_EQ);
                size_t skip_jump = ctx->emit_jump(OpCode::OP_JUMP_IF_FALSE);
                ctx->emit_op(OpCode::OP_POP);
                if (_case.body) {
                    compile_stmt(_case.body.get());
                }
                end_jumps.push_back(ctx->emit_jump(OpCode::OP_JUMP));
                ctx->patch_jump(skip_jump);
            }
            ctx->emit_op(OpCode::OP_POP);
            if (switch_stmt->default_body) {
                compile_stmt(switch_stmt->default_body.get());
            }
            for (size_t j : end_jumps) {
                ctx->patch_jump(j);
            }
            for (size_t bp : loop_stack.back().break_patches) {
                ctx->patch_jump(bp);
            }
            loop_stack.pop_back();
            return;
        }

        default:
            fprintf(stderr, "unhandled statement type\n");
            return;
    }
}

template <typename FnLike>
bool Compiler::compile_function_body(const FnLike *func, FunctionMeta &meta) {
    constexpr bool is_plain_function = std::is_same<FnLike, Function>::value;

    CompilerContext context(&meta, chunk);
    context.origin_module = func->origin_module;
    CompilerContext *saved_ctx = ctx;
    ctx = &context;

    meta.source_file = func->filename;
    meta.origin_module = static_cast<uint8_t>(func->origin_module);
    if constexpr (is_plain_function) {
        if (func->is_enum_ctor) {
            meta.enum_name = func->enum_name;
            meta.variant_name = func->variant_name;
            meta.variant_payload_kind = func->variant_payload_kind;
            meta.variant_struct_fields = func->variant_struct_fields;
        }
    }

    // Seed the line map with the function's definition line
    // so that errors inside the parameter-check preamble point at the function header.
    if (func->line > 0) {
        ctx->emit_line(func->line);
    }

    // track return type for OP_RETURN injection.
    std::string saved_return_type = current_return_type_;
    current_return_type_ = func->return_type ? runtime_type_string(func->return_type.get()) : "";
    // Store the JIT vt of the return value for call-site optimization.
    if (current_return_type_ == "int") {
        meta.return_vt = 1;
    } else if (current_return_type_ == "float" || current_return_type_ == "number") {
        meta.return_vt = 2;
    } else {
        meta.return_vt = 0;
    }

    for (const auto &param : func->params) {
        ctx->declare_local(param.name);
        ctx->lexical_bindings.insert(param.name);
    }
    collect_bindings(func->body.get(), ctx->lexical_bindings);

    // Emit runtime parameter type checks at dynamic/any boundaries for typed parameters.
    //  LOAD_VAR(i)  CHECK_TYPE(type_str, 0)  [STORE_VAR(i)]  POP
    for (const auto &param : func->params) {
        if (!param.type) {
            continue;
        }
        std::string tstr = runtime_type_string(param.type.get());
        if (param.is_rest) {
            if (tstr.empty() || is_one_of(tstr, {"any", "unknown", "void", "never"})) {
                continue;
            }
            ctx->emit_op_short(OpCode::OP_LOAD_VAR, ctx->resolve_local(param.name));
            emit_op_str_byte(OpCode::OP_CHECK_TYPE, tstr, 0);
            ctx->emit_op(OpCode::OP_POP);
            continue;
        }
        if (param.is_optional || param.default_value) {
            // Optional/defaulted parameters may receive null before default evaluation.
            tstr = nari::TypeAnnotation::make_optional(resolve_runtime_type(param.type.get()))->to_string();
        }
        if (tstr == "any" || tstr == "unknown") {
            continue;
        }
        uint16_t var_idx = ctx->resolve_local(param.name);
        ctx->emit_op_short(OpCode::OP_LOAD_VAR, var_idx);
        emit_op_str_byte(OpCode::OP_CHECK_TYPE, tstr, 0);
        emit_store_var_pop(var_idx);
    }

    emit_default_param_init(func->params, true);

    // handle rest params - record the index for the VM
    for (size_t i = 0; i < func->params.size(); i++) {
        if (func->params[i].is_rest) {
            meta.rest_param_index = static_cast<int8_t>(i);
            break;
        }
    }

    if (func->body) {
        compile_stmt(func->body.get());
    }

    // implicit return none at end
    ctx->emit_op(OpCode::OP_LOAD_NONE);
    ctx->emit_op(OpCode::OP_RETURN);

    meta.var_names = context.local_names;

    current_return_type_ = saved_return_type;
    ctx = saved_ctx;
    return true;
}

// Compile every registered class into chunk functions.
// Per class we emit:
//   - one function per declared method (instance, static, and the 'init' ctor,
//     which is separately callable as a normal method: `a.init(x)` works)
//   - <Class>.__init__  : field defaults, then a forward call to 'init' if present
//   - <Class>.__static_init__ : static field defaults (only when some static has one)
bool Compiler::compile_classes() {
    for (const auto &entry : Parser::get_all_registered_classes()) {
        const nari::ClassDecl *cd = entry.second;
        if (!cd) {
            continue;
        }
        // __init__ is emitted for every class, so this doubles as "already compiled".
        // Matters for eval(): compile_classes() walks the whole parser registry each call.
        if (chunk->class_init_idx.count(cd)) {
            continue;
        }
        const std::string &cname = entry.first;

        for (const auto &method : cd->methods) {
            FunctionMeta meta;
            meta.name = cname + "." + method.name;
            meta.param_count = static_cast<uint8_t>(method.params.size());
            meta.capture_count = 0;
            meta.is_lambda = false;
            if (!compile_function_body(&method, meta)) {
                return false;
            }
            chunk->method_func_idx[&method] = static_cast<uint32_t>(chunk->functions.size());
            chunk->functions.push_back(std::move(meta));
        }

        // <Class>.__init__: run field defaults against `this`, then forward to the ctor.
        // Fields come from bc_collect_all_fields so inherited fields are included,
        // in the same parent-first order the ClassLayout uses.
        std::vector<const nari::ClassField *> all_fields;
        bc_collect_all_fields(cd, all_fields);
        const nari::ClassMethod *ctor = bc_find_method(cd, "init");
        if (ctor && !ctor->is_constructor) {
            ctor = nullptr;
        }

        auto emit_synthetic_fn = [&](const std::string &suffix, uint8_t param_count, auto &&emit_body) -> uint32_t {
            FunctionMeta meta;
            meta.name = cname + suffix;
            meta.param_count = param_count;
            meta.capture_count = 0;
            meta.is_lambda = false;
            meta.source_file = cd->filename;
            meta.origin_module = static_cast<uint8_t>(cd->origin_module);

            CompilerContext context(&meta, chunk);
            context.origin_module = cd->origin_module;
            CompilerContext *saved_ctx = ctx;
            ctx = &context;
            if (cd->line > 0) {
                ctx->emit_line(cd->line);
            }
            emit_body();
            ctx->emit_op(OpCode::OP_LOAD_NONE);
            ctx->emit_op(OpCode::OP_RETURN);
            meta.var_names = context.local_names;
            ctx = saved_ctx;

            uint32_t idx = static_cast<uint32_t>(chunk->functions.size());
            chunk->functions.push_back(std::move(meta));
            return idx;
        };

        auto emit_field_default = [&](const nari::ClassField &field, auto &&emit_target) {
            emit_target();
            compile_expr(field.default_value.get());
            emit_runtime_check(field.type.get(), 2);
            emit_op_str(OpCode::OP_SET_PROPERTY, field.name);
            ctx->emit_op(OpCode::OP_POP);
        };

        chunk->class_init_idx[cd] = emit_synthetic_fn(".__init__", static_cast<uint8_t>(ctor ? ctor->params.size() : 0), [&]() {
            if (ctor) {
                for (const auto &param : ctor->params) {
                    ctx->declare_local(param.name);
                    ctx->lexical_bindings.insert(param.name);
                }
            }
            for (const nari::ClassField *field : all_fields) {
                if (field->default_value) {
                    emit_field_default(*field, [&]() { ctx->emit_op(OpCode::OP_LOAD_THIS); });
                }
            }
            if (ctor) {
                ctx->emit_op(OpCode::OP_LOAD_THIS);
                for (size_t i = 0; i < ctor->params.size(); i++) {
                    ctx->emit_op_short(OpCode::OP_LOAD_VAR, static_cast<uint16_t>(i));
                }
                emit_op_str_byte(OpCode::OP_CALL_METHOD, "init", static_cast<uint8_t>(ctor->params.size()));
                ctx->emit_op(OpCode::OP_POP);
            }
        });

        // <Class>.__static_init__: `<Class>.field = <default>` per static field with a default.
        bool any_static_default =
            std::any_of(cd->fields.begin(), cd->fields.end(), [](const nari::ClassField &f) { return f.is_static && f.default_value != nullptr; });
        if (any_static_default) {
            chunk->class_static_init_idx[cd] = emit_synthetic_fn(".__static_init__", 0, [&]() {
                for (const auto &field : cd->fields) {
                    if (field.is_static && field.default_value) {
                        emit_field_default(field, [&]() { emit_load_const_str(cname); });
                    }
                }
            });
        }
        if (failed) {
            return false;
        }
    }
    return !failed;
}

Chunk *Compiler::compile(const FuncList &functions) {
    // Owned here until return; released to the caller on success.
    auto owned = std::make_unique<Chunk>();
    chunk = owned.get();

    // named functions are compiled before <main>, so collect top-level consts first.
    for (const auto &func : functions) {
        if (!func || !starts_with(func->name, top_level_pfx) || !func->body) {
            continue;
        }
        for (const auto &stmt : func->body->stmts) {
            if (!stmt || stmt->stmt_kind != StmtKind::VarDecl) {
                continue;
            }
            const auto *decl = static_cast<const VarDeclStmt *>(stmt.get());
            if (decl->is_const) {
                collect_var_decl_names(decl, global_consts);
            }
        }
    }

    {
        std::set<std::string> global_names;
        for (const auto &func : functions) {
            if (!func || !func->body) {
                continue;
            }
            for (const auto &stmt : func->body->stmts) {
                const auto *decl =
                    ((stmt.get()) != nullptr && (stmt.get())->stmt_kind == StmtKind::VarDecl ? static_cast<const VarDeclStmt *>(stmt.get()) : nullptr);
                if (decl && decl->is_global) {
                    global_names.insert(decl->name);
                }
            }
        }
        for (const auto &func : functions) {
            // an enum variant ctor is synthesized rather than user-written to avoid collision
            if (!func || func->is_enum_ctor) {
                continue;
            }
            const std::string &fname = func->name;
            if (fname.empty() || fname[0] == '<' || fname.find('.') != std::string::npos || starts_with(fname, "__")) {
                continue; // <main>/<lambda_N>, class methods, and compiler internals
            }
            if (global_names.count(fname)) {
                fprintf(
                    stderr,
                    "warning: top-level func '%s' is shadowed by a global of the same name and will never be "
                    "called; rename it\n",
                    fname.c_str()
                );
            }
        }
    }

    std::vector<const Function *> top_level_bodies;
    for (size_t i = 0; i < functions.size(); i++) {
        const Function *func = functions[i].get();
        if (!func) {
            continue;
        }

        if (starts_with(func->name, top_level_pfx)) {
            top_level_bodies.push_back(func);
            continue;
        }
        if (func->name == "__top_level__") {
            continue;
        }

        FunctionMeta meta;
        meta.name = func->name;
        meta.param_count = static_cast<uint8_t>(func->params.size());
        meta.capture_count = 0;
        meta.is_lambda = false;

        if (!compile_function_body(func, meta)) {
            chunk = nullptr;
            return nullptr;
        }

        chunk->functions.push_back(std::move(meta));
    }

    if (!compile_classes()) {
        chunk = nullptr;
        return nullptr;
    }

    FunctionMeta main_func;
    main_func.name = "<main>";
    main_func.param_count = 0;
    main_func.capture_count = 0;
    main_func.is_lambda = false;
    // inherit source_file from the first top-level body that has one.
    for (const Function *body : top_level_bodies) {
        if (body && !body->filename.empty()) {
            main_func.source_file = body->filename;
            break;
        }
    }

    CompilerContext context(&main_func, chunk);
    ctx = &context;
    for (const Function *body : top_level_bodies) {
        if (body && body->body) {
            collect_bindings(body->body.get(), ctx->lexical_bindings);
        }
    }

    // compile all top-level statements from all top-level functions (imports first, then main)
    is_main_scope = true;
    for (const Function *body : top_level_bodies) {
        if (body && body->body) {
            uint32_t module_name_idx = chunk->add_string(body->name);
            if (module_name_idx > UINT16_MAX) {
                fprintf(stderr, "error: too many string constants for module entry\n");
                chunk = nullptr;
                return nullptr;
            }
            ctx->emit_op_short(OpCode::OP_MODULE_ENTRY, static_cast<uint16_t>(module_name_idx));
            // top level statements of every module get folded into <main>,
            // so this gate is here to let only the correct internal module call internal methods
            context.origin_module = body->origin_module;
            compile_stmt(body->body.get());
        }
    }
    is_main_scope = false;

    // implicit return none at end
    ctx->emit_op(OpCode::OP_LOAD_NONE);
    ctx->emit_op(OpCode::OP_RETURN);

    main_func.var_names = context.local_names;

    uint32_t main_idx = static_cast<uint32_t>(chunk->functions.size());
    chunk->functions.push_back(std::move(main_func));
    chunk->main_func_idx = main_idx;

    // snapshot registered type declarations into the chunk so they survive serialization to .naric
    for (const auto &[name, decl] : Parser::get_all_registered_types()) {
        TypeInfo typeInfo;
        typeInfo.name = name;
        typeInfo.is_union = decl->kind == TypeDeclKind::Union;
        if (decl->is_alias() && decl->alias_target) {
            typeInfo.alias_target = decl->alias_target->name;
        }
        for (const auto &field : decl->fields) {
            typeInfo.fields.emplace_back(
                field.name, field.type ? field.type->name : "number", field.type ? field.type->is_array : false, field.type ? field.type->fixed_array_count : 0
            );
        }
        chunk->types.push_back(std::move(typeInfo));
    }

    chunk = nullptr;
    return owned.release();
}

Chunk *compile_bytecode(const FuncList &functions) {
    std::vector<TypeCheckError> tc_errors;
    if (!type_check_program(functions, tc_errors)) {
        for (const auto &err : tc_errors) {
            fprintf(stderr, "%s\n", err.format().c_str());
        }
        return nullptr;
    }
    Compiler compiler;
    std::unique_ptr<Chunk> chunk(compiler.compile(functions));
    if (chunk != nullptr) {
        if (!BytecodeVerifier::verify(*chunk)) {
            return nullptr;
        }
    }
    return chunk.release();
}

typedef const std::vector<std::pair<std::string, std::string>> RenamesVector;

bool merge_naric_into_chunk(Chunk *dest, Chunk *src, const std::string &module_main_name, RenamesVector &renames) {
    // Session-local mangled names (namespace global, exported-function aliases) are renamed to the importer's fresh names
    std::unordered_map<std::string, std::string> rename_map;
    for (const auto &[old_name, new_name] : renames) {
        if (!old_name.empty() && !new_name.empty() && old_name != new_name) {
            rename_map[old_name] = new_name;
        }
    }
    auto renamed = [&](const std::string &name) -> const std::string & {
        auto it = rename_map.find(name);
        return it == rename_map.end() ? name : it->second;
    };

    std::vector<uint32_t> str_remap(src->strings.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(src->strings.size()); i++) {
        str_remap[i] = dest->add_string(renamed(src->strings[i]));
    }

    uint32_t dest_func_base = static_cast<uint32_t>(dest->functions.size());
    std::vector<uint32_t> func_remap(src->functions.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(src->functions.size()); i++) {
        func_remap[i] = dest_func_base + i;
    }

    auto remap_constants = [&](std::vector<Constant> &consts) -> bool {
        for (auto &c : consts) {
            if (c.type == Constant::Type::STRING) {
                if (c.string_idx >= str_remap.size()) {
                    fprintf(stderr, "merge_naric_into_chunk: constant string index out of range\n");
                    return false;
                }
                c.string_idx = str_remap[c.string_idx];
            } else if (c.type == Constant::Type::FUNCTION) {
                if (c.func_idx >= func_remap.size()) {
                    fprintf(stderr, "merge_naric_into_chunk: constant function index out of range\n");
                    return false;
                }
                c.func_idx = func_remap[c.func_idx];
            }
        }
        return true;
    };

    auto remap_bytecode = [&](ByteArray &code) -> bool {
        auto need = [&](size_t p, size_t n) -> bool { return p <= code.size() && n <= code.size() - p; };
        auto rd16 = [&](size_t p) -> uint16_t { return (static_cast<uint16_t>(code[p] << 8)) | code[p + 1]; };
        auto wr16 = [&](size_t p, uint16_t v) {
            code[p] = (v >> 8) & 0xFF;
            code[p + 1] = v & 0xFF;
        };
        auto remap_string_operand = [&](size_t p, const char *what) -> bool {
            if (!need(p, 2)) {
                fprintf(stderr, "merge_naric_into_chunk: truncated %s operand\n", what);
                return false;
            }
            uint16_t idx = rd16(p);
            if (idx >= str_remap.size()) {
                fprintf(stderr, "merge_naric_into_chunk: %s string index out of range\n", what);
                return false;
            }
            wr16(p, static_cast<uint16_t>(str_remap[idx]));
            return true;
        };

        size_t pc = 0;
        while (pc < code.size()) {
            size_t op_pc = pc;
            OpCode op = static_cast<OpCode>(code[pc++]);
            switch (op) {
                // 2-byte string index or 0xFFFF sentinel
                case OpCode::OP_FORMAT_VALUE:
                    if (!need(pc, 2)) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated operand at pc=%zu\n", op_pc);
                        return false;
                    }
                    if (rd16(pc) != 0xFFFF && !remap_string_operand(pc, "format spec")) {
                        return false;
                    }
                    pc += 2;
                    break;

                // 1-byte argc + 2-byte string index (remap)
                case OpCode::OP_CALL:
                    if (!need(pc, 3)) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated call operands at pc=%zu\n", op_pc);
                        return false;
                    }
                    if (!remap_string_operand(pc + 1, "callee label")) {
                        return false;
                    }
                    pc += 3;
                    break;

                // 2-byte string index (remap)
                case OpCode::OP_CALL_SPREAD:
                case OpCode::OP_LOAD_GLOBAL:
                case OpCode::OP_STORE_GLOBAL:
                case OpCode::OP_MODULE_ENTRY:
                case OpCode::OP_GET_PROPERTY:
                case OpCode::OP_SET_PROPERTY:
                case OpCode::OP_OBJECT_SET:
                case OpCode::OP_STR_APPEND_GLOBAL:
                    if (!remap_string_operand(pc, "name")) {
                        return false;
                    }
                    pc += 2;
                    break;

                // 2-byte func_idx, 2-byte count, then count * (1-byte source + 2-byte index)
                case OpCode::OP_MAKE_CLOSURE: {
                    if (!need(pc, 4)) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated closure header at pc=%zu\n", op_pc);
                        return false;
                    }
                    uint16_t fidx = rd16(pc);
                    if (fidx >= func_remap.size()) {
                        fprintf(stderr, "merge_naric_into_chunk: closure function index out of range\n");
                        return false;
                    }
                    wr16(pc, static_cast<uint16_t>(func_remap[fidx]));
                    pc += 2;
                    uint16_t cap_count = rd16(pc);
                    pc += 2;
                    if (!need(pc, static_cast<size_t>((cap_count)) * 3)) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated closure captures at pc=%zu\n", op_pc);
                        return false;
                    }
                    for (uint16_t c = 0; c < cap_count; c++) {
                        uint8_t source = code[pc++]; // 0=local, 1=capture, 2=global
                        if (source == 2) {
                            if (!remap_string_operand(pc, "closure global capture")) {
                                return false;
                            }
                        }
                        pc += 2;
                    }
                    break;
                }

                case OpCode::OP_NEW_INSTANCE:
                case OpCode::OP_CHECK_TYPE:
                case OpCode::OP_CALL_METHOD:
                    if (!remap_string_operand(pc, "3-byte string")) {
                        return false;
                    }
                    if (!need(pc + 2, 1)) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated 3-byte operand at pc=%zu\n", op_pc);
                        return false;
                    }
                    pc += 3;
                    break;

                case OpCode::OP_MAKE_REGEX:
                    if (!remap_string_operand(pc, "regex pattern")) {
                        return false;
                    }
                    if (!remap_string_operand(pc + 2, "regex flags")) {
                        return false;
                    }
                    pc += 4;
                    break;

                default: {
                    int opsize = opcode_operand_size(op);
                    if (opsize < 0) {
                        fprintf(stderr, "merge_naric_into_chunk: unknown opcode 0x%02X at pc=%zu\n", static_cast<unsigned>(op), op_pc);
                        return false;
                    }
                    if (!need(pc, static_cast<size_t>(opsize))) {
                        fprintf(stderr, "merge_naric_into_chunk: truncated operand at pc=%zu\n", op_pc);
                        return false;
                    }
                    pc += static_cast<size_t>(opsize);
                    break;
                }
            }
        }
        return true;
    };

    std::vector<FunctionMeta> remapped_functions;
    remapped_functions.reserve(src->functions.size());

    for (uint32_t i = 0; i < static_cast<uint32_t>(src->functions.size()); i++) {
        FunctionMeta meta = src->functions[i];
        if (i == src->main_func_idx) {
            meta.name = module_main_name;
        } else {
            meta.name = renamed(meta.name);
        }
        if (!remap_constants(meta.constants)) {
            return false;
        }
        if (!remap_bytecode(meta.code)) {
            return false;
        }
        remapped_functions.push_back(std::move(meta));
    }

    for (auto &meta : remapped_functions) {
        dest->functions.push_back(std::move(meta));
    }
    return true;
}

AppendedCode Compiler::compile_append(Chunk *existing, const FuncList &functions, const std::string &entry_name) {
    AppendedCode out;
    // Eval'd / REPL / dynamically loaded source goes through the same static
    // type checker as whole programs before it is appended to the live chunk.
    {
        std::vector<TypeCheckError> tc_errors;
        if (!type_check_program(functions, tc_errors)) {
            for (const auto &err : tc_errors) {
                fprintf(stderr, "%s\n", err.format().c_str());
            }
            out.ok = false;
            return out;
        }
    }
    chunk = existing; // borrowed: never deleted here, and main_func_idx is left alone

    for (const auto &fptr : functions) {
        const Function *func = fptr.get();
        if (!func || func->name == "__top_level__") {
            continue;
        }

        FunctionMeta meta;
        meta.name = func->name;
        meta.param_count = static_cast<uint8_t>(func->params.size());
        meta.capture_count = 0;
        meta.is_lambda = false;

        // Top-level code syncs its vars to globals, so later lines/evals see them.
        const bool saved_main_scope = is_main_scope;
        if (starts_with(func->name, top_level_pfx)) {
            is_main_scope = true;
        }
        const bool compiled = compile_function_body(func, meta);
        is_main_scope = saved_main_scope;
        if (!compiled) {
            out.ok = false;
            return out;
        }

        uint32_t idx = static_cast<uint32_t>(chunk->functions.size());
        chunk->functions.push_back(std::move(meta));
        if (!entry_name.empty() && func->name == entry_name) {
            out.entry_idx = idx;
        } else if (starts_with(func->name, top_level_pfx)) {
            out.toplevel_idxs.push_back(idx);
        }
    }

    if (!compile_classes()) { // classes declared inside the eval'd source
        out.ok = false;
        return out;
    }
    return out;
}

AppendedCode compile_bytecode_append(Chunk *existing, const FuncList &functions, const std::string &entry_name) {
    Compiler compiler;
    return compiler.compile_append(existing, functions, entry_name);
}

} // namespace bytecode
} // namespace nari
