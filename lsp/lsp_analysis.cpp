/*
  lsp_analysis.cpp
  Analysis helpers split verbatim from lsp/lsp_server.cpp.
*/

#include "lsp_analysis.h"
#include "builtins/builtin_lists.h"
#include "common_data.h"
#include "module_origin.h"
#include "prelude_enums.h"
#include "type_checker/checker.h"

#include <cctype>
#include <fstream>
#include <sstream>

#ifndef DISABLE_PARSER
extern const std::string &nari_std_module_source(const std::string &name);
#endif

//  AST walker: collects symbols from a parsed FuncList

#ifndef DISABLE_PARSER

// Unused-variable analysis

// Forward declarations
void collect_expr_reads(const nari::Expr *expr, std::unordered_set<std::string> &reads) {
    if (!expr) {
        return;
    }
    switch (expr->kind) {
        case nari::ExprKind::Ident:
            reads.insert(static_cast<const nari::IdentExpr *>(expr)->name);
            break;
        case nari::ExprKind::Unary:
            collect_expr_reads(static_cast<const nari::UnaryExpr *>(expr)->operand.get(), reads);
            break;
        case nari::ExprKind::Binary: {
            const auto *b = static_cast<const nari::BinaryExpr *>(expr);
            collect_expr_reads(b->left.get(), reads);
            collect_expr_reads(b->right.get(), reads);
            break;
        }
        case nari::ExprKind::Call: {
            const auto *c = static_cast<const nari::CallExpr *>(expr);
            collect_expr_reads(c->callee.get(), reads);
            for (const auto &a : c->args) {
                collect_expr_reads(a.get(), reads);
            }
            break;
        }
        case nari::ExprKind::Index: {
            const auto *ie = static_cast<const nari::IndexExpr *>(expr);
            collect_expr_reads(ie->object.get(), reads);
            collect_expr_reads(ie->index.get(), reads);
            break;
        }
        case nari::ExprKind::Member:
            collect_expr_reads(static_cast<const nari::MemberExpr *>(expr)->object.get(), reads);
            break;
        case nari::ExprKind::Ternary: {
            const auto *te = static_cast<const nari::TernaryExpr *>(expr);
            collect_expr_reads(te->condition.get(), reads);
            collect_expr_reads(te->true_expr.get(), reads);
            collect_expr_reads(te->false_expr.get(), reads);
            break;
        }
        case nari::ExprKind::ArrayLiteral:
            for (const auto &el : static_cast<const nari::ArrayLiteralExpr *>(expr)->elements) {
                collect_expr_reads(el.get(), reads);
            }
            break;
        case nari::ExprKind::ObjectLiteral:
            for (const auto &[k, v] : static_cast<const nari::ObjectLiteralExpr *>(expr)->entries) {
                collect_expr_reads(v.get(), reads);
            }
            break;
        case nari::ExprKind::Function: {
            const auto *fe = static_cast<const nari::FunctionExpr *>(expr);
            if (fe->body) {
                collect_stmts_reads(fe->body->stmts, reads);
            }
            break;
        }
        case nari::ExprKind::Spawn: {
            const auto *se = static_cast<const nari::SpawnExpr *>(expr);
            if (se->body) {
                collect_stmts_reads(se->body->stmts, reads);
            }
            break;
        }
        case nari::ExprKind::Match: {
            const auto *me = static_cast<const nari::MatchExpr *>(expr);
            collect_expr_reads(me->scrutinee.get(), reads);
            for (const auto &arm : me->arms) {
                collect_expr_reads(arm.body.get(), reads);
            }
            break;
        }
        default:
            break;
    }
}

void collect_stmt_reads(const nari::Stmt *stmt, std::unordered_set<std::string> &reads) {
    if (!stmt) {
        return;
    }
    switch (stmt->stmt_kind) {
        case nari::StmtKind::Expr:
            collect_expr_reads(static_cast<const nari::ExprStmt *>(stmt)->expr.get(), reads);
            break;
        case nari::StmtKind::VarDecl:
            collect_expr_reads(static_cast<const nari::VarDeclStmt *>(stmt)->initializerExpr.get(), reads);
            break;
        case nari::StmtKind::Assign:
            // target (string) is the write destination, only value is a read
            collect_expr_reads(static_cast<const nari::AssignStmt *>(stmt)->value.get(), reads);
            break;
        case nari::StmtKind::IndexAssign: {
            const auto *ia = static_cast<const nari::IndexAssignStmt *>(stmt);
            collect_expr_reads(ia->target.get(), reads); // obj/arr itself is read
            collect_expr_reads(ia->value.get(), reads);
            break;
        }
        case nari::StmtKind::Block:
            collect_stmts_reads(static_cast<const nari::BlockStmt *>(stmt)->stmts, reads);
            break;
        case nari::StmtKind::If: {
            const auto *is = static_cast<const nari::IfStmt *>(stmt);
            collect_expr_reads(is->cond.get(), reads);
            collect_stmt_reads(is->then_branch.get(), reads);
            collect_stmt_reads(is->else_branch.get(), reads);
            break;
        }
        case nari::StmtKind::While: {
            const auto *ws = static_cast<const nari::WhileStmt *>(stmt);
            collect_expr_reads(ws->cond.get(), reads);
            collect_stmt_reads(ws->body.get(), reads);
            break;
        }
        case nari::StmtKind::For: {
            const auto *fs = static_cast<const nari::ForStmt *>(stmt);
            collect_stmt_reads(fs->init.get(), reads);
            collect_expr_reads(fs->cond.get(), reads);
            collect_stmt_reads(fs->post.get(), reads);
            collect_stmt_reads(fs->body.get(), reads);
            break;
        }
        case nari::StmtKind::ForEach: {
            const auto *fe = static_cast<const nari::ForEachStmt *>(stmt);
            collect_expr_reads(fe->iterable.get(), reads);
            collect_stmt_reads(fe->body.get(), reads);
            break;
        }
        case nari::StmtKind::Return:
            collect_expr_reads(static_cast<const nari::ReturnStmt *>(stmt)->value.get(), reads);
            break;
        case nari::StmtKind::Switch: {
            const auto *ss = static_cast<const nari::SwitchStmt *>(stmt);
            collect_expr_reads(ss->value.get(), reads);
            for (const auto &c : ss->cases) {
                collect_expr_reads(c.match.get(), reads);
                if (c.body) {
                    collect_stmts_reads(c.body->stmts, reads);
                }
            }
            if (ss->default_body) {
                collect_stmts_reads(ss->default_body->stmts, reads);
            }
            break;
        }
        default:
            break;
    }
}

void collect_stmts_reads(const std::vector<nari::StmtPtr> &stmts, std::unordered_set<std::string> &reads) {
    for (const auto &sp : stmts) {
        collect_stmt_reads(sp.get(), reads);
    }
}

void collect_local_decls_stmts(const std::vector<nari::StmtPtr> &stmts, std::vector<LocalDecl> &out) {
    for (const auto &sp : stmts) {
        collect_local_decls_stmt(sp.get(), out);
    }
}

void collect_local_decls_stmt(const nari::Stmt *stmt, std::vector<LocalDecl> &out) {
    if (!stmt) {
        return;
    }
    switch (stmt->stmt_kind) {
        case nari::StmtKind::VarDecl: {
            const auto *vd = static_cast<const nari::VarDeclStmt *>(stmt);
            if (vd->is_global != nari::VarDeclCtrl::LOCAL) {
                break;
            }
            if (vd->destructure_kind == nari::DestructureKind::None) {
                if (!vd->name.empty() && vd->name[0] != '_') {
                    out.push_back({ vd->name, stmt->line, stmt->col });
                }
            } else if (vd->destructure_kind == nari::DestructureKind::Array) {
                for (const auto &nm : vd->array_names) {
                    if (!nm.empty() && nm[0] != '_') {
                        out.push_back({ nm, stmt->line, stmt->col });
                    }
                }
            } else {
                for (const auto &[k, loc] : vd->object_bindings) {
                    if (!loc.empty() && loc[0] != '_') {
                        out.push_back({ loc, stmt->line, stmt->col });
                    }
                }
            }
            break;
        }
        case nari::StmtKind::ForEach: {
            const auto *fe = static_cast<const nari::ForEachStmt *>(stmt);
            if (!fe->var.empty() && fe->var[0] != '_') {
                out.push_back({ fe->var, stmt->line, stmt->col });
            }
            collect_local_decls_stmt(fe->body.get(), out);
            break;
        }
        case nari::StmtKind::For: {
            const auto *fs = static_cast<const nari::ForStmt *>(stmt);
            collect_local_decls_stmt(fs->init.get(), out);
            collect_local_decls_stmt(fs->body.get(), out);
            break;
        }
        case nari::StmtKind::Block:
            collect_local_decls_stmts(static_cast<const nari::BlockStmt *>(stmt)->stmts, out);
            break;
        case nari::StmtKind::If: {
            const auto *is = static_cast<const nari::IfStmt *>(stmt);
            collect_local_decls_stmt(is->then_branch.get(), out);
            collect_local_decls_stmt(is->else_branch.get(), out);
            break;
        }
        case nari::StmtKind::While:
            collect_local_decls_stmt(static_cast<const nari::WhileStmt *>(stmt)->body.get(), out);
            break;
        case nari::StmtKind::Switch: {
            const auto *ss = static_cast<const nari::SwitchStmt *>(stmt);
            for (const auto &c : ss->cases) {
                if (c.body) {
                    collect_local_decls_stmts(c.body->stmts, out);
                }
            }
            if (ss->default_body) {
                collect_local_decls_stmts(ss->default_body->stmts, out);
            }
            break;
        }
        default:
            break;
    }
}

// Type-system diagnostics: run the same compile-time checker the compiler
// uses (required annotations, assignability, arity, definite returns) over
// the parsed document and surface its errors for this file.
void emit_type_check_diagnostics(const FuncList &funcs, const std::string &doc_filename, json &diagnostics, nari::TypeCheckInfo *type_info) {
    std::vector<nari::TypeCheckError> errors;
    nari::type_check_program(funcs, errors, type_info);
    for (const auto &err : errors) {
        if (!err.filename.empty() && err.filename != doc_filename) {
            continue;
        }
        int lsp_line = std::max(0, err.line - 1);
        int lsp_col = std::max(0, err.col - 1);
        json rs, re, rng;
        rs["line"] = int64_t(lsp_line);
        rs["character"] = int64_t(lsp_col);
        re["line"] = int64_t(lsp_line);
        re["character"] = int64_t(lsp_col + 1);
        rng["start"] = std::move(rs);
        rng["end"] = std::move(re);
        json diag;
        diag["range"] = std::move(rng);
        diag["severity"] = int64_t(1); // Error
        diag["message"] = err.message;
        diag["source"] = "nari";
        diagnostics.push_back(std::move(diag));
    }
}

void emit_unused_warnings(const FuncList &funcs, const std::string &doc_filename, const std::vector<std::string> &source_lines, json &diagnostics) {
    for (const auto &fn : funcs) {
        if (!fn || !fn->body) {
            continue;
        }
        if (fn->filename != doc_filename) {
            continue;
        }
        if (starts_with(fn->name, "__top_level__")) {
            continue;
        }
        if (starts_with(fn->name, "__module_namespace_")) {
            continue;
        }
        if (starts_with(fn->name, "__module_export_")) {
            continue;
        }

        // Collect every identifier that is *read* anywhere in the body
        std::unordered_set<std::string> reads;
        collect_stmts_reads(fn->body->stmts, reads);

        // Collect local declarations
        std::vector<LocalDecl> locals;
        collect_local_decls_stmts(fn->body->stmts, locals);

        // Scan a source line to find the 1-based column of `word` as a whole identifier,
        // starting at `search_from` (0-based byte offset).  Returns -1 if not found.
        auto find_word_col = [](const std::string &src_line, const std::string &word, size_t search_from = 0) -> int {
            size_t pos = search_from;
            while ((pos = src_line.find(word, pos)) != std::string::npos) {
                bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src_line[pos - 1])) && src_line[pos - 1] != '_');
                size_t end = pos + word.size();
                bool right_ok = (end >= src_line.size()) || (!std::isalnum(static_cast<unsigned char>(src_line[end])) && src_line[end] != '_');
                if (left_ok && right_ok) {
                    return static_cast<int>(pos) + 1;
                }
                pos++;
            }
            return -1;
        };

        // resolve the real column of `name` on `ast_line`
        auto resolve_col = [&](const std::string &name, int ast_line, int ast_col) -> int {
            if (ast_line >= 1 && ast_line <= static_cast<int>(source_lines.size())) {
                size_t from = (ast_col > 1) ? static_cast<size_t>(ast_col - 1) : 0;
                int found = find_word_col(source_lines[ast_line - 1], name, from);
                if (found > 0) {
                    return found;
                }
            }
            return ast_col;
        };

        auto appears_after = [&](const std::string &name, int line, int col) -> bool {
            if (name.empty()) {
                return false;
            }
            int start_line = std::max(1, line);
            int end_line = static_cast<int>(source_lines.size());
            for (int cur_line = start_line; cur_line <= end_line; cur_line++) {
                size_t from = 0;
                if (cur_line == line) {
                    from = static_cast<size_t>(std::max(0, col - 1 + static_cast<int>(name.size())));
                }
                if (find_word_col(source_lines[cur_line - 1], name, from) > 0) {
                    return true;
                }
            }
            return false;
        };

        auto emit_unused = [&](const std::string &name, int line, int col) {
            int lsp_line = std::max(0, line - 1);
            int lsp_col = std::max(0, col - 1);
            json rs, re, rng;
            rs["line"] = int64_t(lsp_line);
            rs["character"] = int64_t(lsp_col);
            re["line"] = int64_t(lsp_line);
            re["character"] = int64_t(lsp_col + static_cast<int>(name.size()));
            rng["start"] = std::move(rs);
            rng["end"] = std::move(re);

            json diag;
            diag["range"] = std::move(rng);
            diag["severity"] = int64_t(4); // 4 = hint
            diag["message"] = "'" + name + "' is declared but never used";
            diag["source"] = "nari";
            diag["tags"] = json::array({ int64_t(1) }); // DiagnosticTag.Unnecessary
            diagnostics.push_back(std::move(diag));
        };

        for (const auto &loc : locals) {
            if (reads.count(loc.name)) {
                continue;
            }
            int col = resolve_col(loc.name, loc.line, loc.col);
            if (appears_after(loc.name, loc.line, col)) {
                continue;
            }
            emit_unused(loc.name, loc.line, col);
        }

        // check parameters: scan signature line after '(' to find real column.
        for (const auto &p : fn->params) {
            if (p.name.empty() || p.name[0] == '_') {
                continue;
            }
            if (reads.count(p.name)) {
                continue;
            }
            int param_col = fn->col > 0 ? fn->col : 1;
            if (fn->line >= 1 && fn->line <= static_cast<int>(source_lines.size())) {
                const std::string &sig_line = source_lines[fn->line - 1];
                size_t paren = sig_line.find('(');
                int found = find_word_col(sig_line, p.name, paren != std::string::npos ? paren : 0);
                if (found > 0) {
                    param_col = found;
                }
            }
            if (appears_after(p.name, fn->line, param_col)) {
                continue;
            }
            emit_unused(p.name, fn->line, param_col);
        }
    }
}

std::string build_func_sig(const nari::Function &func, const std::string &name_override) {
    const std::string &fname = name_override.empty() ? func.name : name_override;
    std::string sig = "func " + fname + "(";
    for (size_t i = 0; i < func.params.size(); ++i) {
        if (i) {
            sig += ", ";
        }
        const auto &p = func.params[i];
        if (p.is_rest) {
            sig += "...";
        }
        sig += p.name;
        if (p.type) {
            sig += ": " + p.type->to_string();
        }
        if (p.default_value) {
            sig += p.default_value->kind == nari::ExprKind::Null ? " = null" : " = ...";
        }
    }
    sig += ")";
    if (func.return_type) {
        sig += " -> " + func.return_type->to_string();
    }
    return sig;
}

std::string build_method_sig(const nari::ClassMethod &method, const std::string &owner_class) {
    std::string s;
    if (method.is_static) {
        s += "static ";
    }
    if (!owner_class.empty()) {
        s += owner_class + ".";
    }
    s += method.name + "(";
    for (size_t i = 0; i < method.params.size(); ++i) {
        if (i) {
            s += ", ";
        }
        const auto &p = method.params[i];
        if (p.is_rest) {
            s += "...";
        }
        s += p.name;
        if (p.type) {
            s += ": " + p.type->to_string();
        }
        if (p.default_value) {
            s += p.default_value->kind == nari::ExprKind::Null ? " = null" : " = ...";
        }
    }
    s += ")";
    if (method.return_type) {
        s += " -> " + method.return_type->to_string();
    }
    return s;
}

int find_identifier_col_in_line(const std::string &src_line, const std::string &word, size_t search_from) {
    size_t pos = search_from;
    while ((pos = src_line.find(word, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(src_line[pos - 1])) && src_line[pos - 1] != '_');
        size_t end = pos + word.size();
        bool right_ok = (end >= src_line.size()) || (!std::isalnum(static_cast<unsigned char>(src_line[end])) && src_line[end] != '_');
        if (left_ok && right_ok) {
            return static_cast<int>(pos) + 1; // 1-based
        }
        ++pos;
    }
    return -1;
}

int resolve_identifier_col(const std::vector<std::string> &source_lines, const std::string &name, int ast_line, int ast_col, size_t search_from) {
    if (ast_line >= 1 && ast_line <= static_cast<int>(source_lines.size())) {
        int found = find_identifier_col_in_line(source_lines[ast_line - 1], name, search_from);
        if (found > 0) {
            return found;
        }
    }
    return ast_col;
}

std::string infer_annotation_type(const nari::TypeAnnotation *t) {
    if (!t) {
        return "";
    }
    return t->to_string();
}

std::string normalize_method_receiver_type(std::string type_name) {
    if (type_name == "arrays") {
        return "array";
    }
    if (type_name == "objects") {
        return "object";
    }
    if (type_name == "strings") {
        return "string";
    }
    if (type_name.size() >= 2 && type_name.compare(type_name.size() - 2, 2, "[]") == 0) {
        return "array";
    }
    if (starts_with(type_name, "Array<") || type_name == "Array") {
        return "array";
    }
    return type_name;
}

static std::string trim_lsp_type(std::string s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    size_t e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

std::vector<std::string> split_generic_type_args(const std::string &type_name, const std::string &base) {
    std::string t = trim_lsp_type(type_name);
    if (t.size() <= base.size() + 2 || t.compare(0, base.size(), base) != 0 || t[base.size()] != '<' || t.back() != '>') {
        return {};
    }
    std::vector<std::string> args;
    int depth = 0;
    bool in_str = false;
    char quote = 0;
    size_t start = base.size() + 1;
    for (size_t i = start; i + 1 < t.size(); ++i) {
        char c = t[i];
        if (in_str) {
            if (c == '\\') {
                ++i;
            } else if (c == quote) {
                in_str = false;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            in_str = true;
            quote = c;
            continue;
        }
        if (c == '<' || c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == '>' || c == ')' || c == ']' || c == '}') {
            if (depth > 0) {
                --depth;
            }
        } else if (c == ',' && depth == 0) {
            args.push_back(trim_lsp_type(t.substr(start, i - start)));
            start = i + 1;
        }
    }
    std::string last = trim_lsp_type(t.substr(start, t.size() - start - 1));
    if (!last.empty()) {
        args.push_back(std::move(last));
    }
    return args;
}

std::string type_member_detail(const std::string &type_name, const std::string &member) {
    std::string t = trim_lsp_type(type_name);
    if (starts_with(t, "Handle")) {
        auto args = split_generic_type_args(t, "Handle");
        std::string inner = args.empty() ? "any" : args[0];
        if (member == "await") {
            return "await: " + inner;
        }
        if (member == "ready" || member == "failed") {
            return member + ": bool";
        }
        if (member == "error") {
            return "error: any";
        }
        if (member == "status_code" || member == "duration") {
            return member + ": int";
        }
        return "";
    }
    if (starts_with(t, "Result")) {
        auto args = split_generic_type_args(t, "Result");
        std::string ok_ty = args.size() > 0 ? args[0] : "any";
        std::string err_ty = args.size() > 1 ? args[1] : "any";
        if (member == "is_ok" || member == "is_err") {
            return "func " + member + "() -> bool";
        }
        if (member == "unwrap") {
            return "func unwrap() -> " + ok_ty;
        }
        if (member == "unwrap_err") {
            return "func unwrap_err() -> " + err_ty;
        }
        if (member == "expect") {
            return "func expect(msg: string) -> " + ok_ty;
        }
        if (member == "unwrap_or") {
            return "func unwrap_or(default: " + ok_ty + ") -> " + ok_ty;
        }
        if (member == "map" || member == "map_err" || member == "and_then" || member == "or_else") {
            return "func " + member + "(f: function)";
        }
        return "";
    }
    if (starts_with(t, "Option")) {
        auto args = split_generic_type_args(t, "Option");
        std::string val_ty = args.empty() ? "any" : args[0];
        if (member == "is_some" || member == "is_none") {
            return "func " + member + "() -> bool";
        }
        if (member == "unwrap") {
            return "func unwrap() -> " + val_ty;
        }
        if (member == "expect") {
            return "func expect(msg: string) -> " + val_ty;
        }
        if (member == "unwrap_or") {
            return "func unwrap_or(default: " + val_ty + ") -> " + val_ty;
        }
        if (member == "map" || member == "and_then" || member == "or_else" || member == "filter") {
            return "func " + member + "(f: function)";
        }
        return "";
    }
    return "";
}

static std::string unwrap_special_member_type(const std::string &type_name, const std::string &member) {
    std::string t = trim_lsp_type(type_name);
    if (starts_with(t, "Handle") && member == "await") {
        auto args = split_generic_type_args(t, "Handle");
        return args.empty() ? "any" : args[0];
    }
    if (starts_with(t, "Result")) {
        auto args = split_generic_type_args(t, "Result");
        std::string ok_ty = args.size() > 0 ? args[0] : "any";
        std::string err_ty = args.size() > 1 ? args[1] : "any";
        if (member == "unwrap" || member == "expect" || member == "unwrap_or" || member == "map" || member == "and_then" || member == "or_else") {
            return ok_ty;
        }
        if (member == "unwrap_err") {
            return err_ty;
        }
        if (member == "is_ok" || member == "is_err") {
            return "bool";
        }
        return "";
    }
    if (starts_with(t, "Option")) {
        auto args = split_generic_type_args(t, "Option");
        std::string val_ty = args.empty() ? "any" : args[0];
        if (member == "unwrap" || member == "expect" || member == "unwrap_or" || member == "map" || member == "and_then" || member == "or_else" ||
            member == "filter") {
            return val_ty;
        }
        if (member == "is_some" || member == "is_none") {
            return "bool";
        }
        return "";
    }
    return "";
}

static std::string detail_return_type(const std::string &detail) {
    size_t arrow = detail.rfind(" -> ");
    if (arrow == std::string::npos) {
        return "";
    }
    return trim_lsp_type(detail.substr(arrow + 4));
}

// The parser registry only holds the current document's enums (it is
// cleared per parse), so the prelude enums also need a fallback entry.
std::string variant_ctor_enum_name(const std::string &name) {
    const size_t sep = name.find("::");
    if (sep != std::string::npos) {
        const std::string enum_name = name.substr(0, sep);
        const std::string variant_name = name.substr(sep + 2);
        auto it = Parser::get_all_registered_enums().find(enum_name);
        if (it != Parser::get_all_registered_enums().end() && it->second) {
            for (const auto &variant : it->second->variants) {
                if (variant.name == variant_name) {
                    return enum_name;
                }
            }
        }
        if (!nari::prelude_enums::enum_for_variant(enum_name, variant_name).empty()) {
            return enum_name;
        }
        return "";
    }
    for (const auto &[enum_name, decl] : Parser::get_all_registered_enums()) {
        if (!decl) {
            continue;
        }
        for (const auto &variant : decl->variants) {
            if (variant.name == name) {
                return enum_name;
            }
        }
    }
    if (std::string_view owner = nari::prelude_enums::enum_for_unscoped_variant(name); !owner.empty()) {
        return std::string(owner);
    }
    return "";
}

std::string infer_expr_type(const nari::Expr *e) {
    if (!e) {
        return "";
    }
    switch (e->kind) {
        case nari::ExprKind::Ident: {
            const auto *ident = static_cast<const nari::IdentExpr *>(e);
            std::string en = variant_ctor_enum_name(ident->name);
            if (!en.empty()) {
                return en;
            }
            return "";
        }
        case nari::ExprKind::Regex:
            return "regex";
        case nari::ExprKind::String:
            return "string";
        case nari::ExprKind::Number:
            return "number";
        case nari::ExprKind::Bool:
            return "bool";
        case nari::ExprKind::Null:
            return "null";
        case nari::ExprKind::ArrayLiteral:
            return "array";
        case nari::ExprKind::ObjectLiteral:
            return "object";
        case nari::ExprKind::Function:
            return "function";
        // new ClassName(...) -> returns the class name as the inferred type
        case nari::ExprKind::New: {
            const auto *ne = static_cast<const nari::NewExpr *>(e);
            return ne->class_name; // user-defined class type
        }
        // Regex method results
        case nari::ExprKind::Call: {
            const auto *ce = static_cast<const nari::CallExpr *>(e);
            // Enum variant ctor call -> the enum type (Ok(x) -> Result).
            if (ce->callee && ce->callee->kind == nari::ExprKind::Ident) {
                std::string en = variant_ctor_enum_name(static_cast<const nari::IdentExpr *>(ce->callee.get())->name);
                if (!en.empty()) {
                    return en;
                }
            }
            // /pattern/.test(...) -> bool;  /pattern/.exec(...) -> object|null
            if (ce->callee && ce->callee->kind == nari::ExprKind::Member) {
                const auto *me = static_cast<const nari::MemberExpr *>(ce->callee.get());
                if (me->object && me->object->kind == nari::ExprKind::Regex) {
                    if (me->member == "test") {
                        return "bool";
                    }
                    if (me->member == "exec") {
                        return "object";
                    }
                }
            }
            return "";
        }
        default:
            return "";
    }
}

bool is_scope_owner_kind(int kind) {
    return kind == CK_Function || kind == CK_Method;
}

// Collect the expressions of every `return` in a body, without going into nested functions/spawns.
void collect_return_exprs_stmt(const nari::Stmt *stmt, std::vector<const nari::Expr *> &out);

void collect_return_exprs_stmts(const std::vector<nari::StmtPtr> &stmts, std::vector<const nari::Expr *> &out) {
    for (const auto &sp : stmts) {
        collect_return_exprs_stmt(sp.get(), out);
    }
}

void collect_return_exprs_stmt(const nari::Stmt *s, std::vector<const nari::Expr *> &out) {
    if (!s) {
        return;
    }
    switch (s->stmt_kind) {
        case nari::StmtKind::Return:
            if (const nari::Expr *v = static_cast<const nari::ReturnStmt *>(s)->value.get()) {
                out.push_back(v);
            }
            break;
        case nari::StmtKind::Block:
            collect_return_exprs_stmts(static_cast<const nari::BlockStmt *>(s)->stmts, out);
            break;
        case nari::StmtKind::If: {
            const auto *is = static_cast<const nari::IfStmt *>(s);
            collect_return_exprs_stmt(is->then_branch.get(), out);
            collect_return_exprs_stmt(is->else_branch.get(), out);
            break;
        }
        case nari::StmtKind::While:
            collect_return_exprs_stmt(static_cast<const nari::WhileStmt *>(s)->body.get(), out);
            break;
        case nari::StmtKind::For: {
            const auto *fs = static_cast<const nari::ForStmt *>(s);
            collect_return_exprs_stmt(fs->init.get(), out);
            collect_return_exprs_stmt(fs->body.get(), out);
            break;
        }
        case nari::StmtKind::ForEach:
            collect_return_exprs_stmt(static_cast<const nari::ForEachStmt *>(s)->body.get(), out);
            break;
        case nari::StmtKind::Switch: {
            const auto *ss = static_cast<const nari::SwitchStmt *>(s);
            for (const auto &c : ss->cases) {
                if (c.body) {
                    collect_return_exprs_stmts(c.body->stmts, out);
                }
            }
            if (ss->default_body) {
                collect_return_exprs_stmts(ss->default_body->stmts, out);
            }
            break;
        }
        default:
            break;
    }
}

// attempt to infer the type of one returned expression.
std::string infer_return_expr_type(const nari::Expr *e, const std::vector<SymInfo> &known, int depth) {
    if (!e || depth > 4) {
        return "";
    }
    std::string simple = infer_expr_type(e);
    if (!simple.empty()) {
        return simple;
    }
    if (e->kind == nari::ExprKind::Call) {
        const auto *call = static_cast<const nari::CallExpr *>(e);
        if (call->callee && call->callee->kind == nari::ExprKind::Ident) {
            const std::string &name = static_cast<const nari::IdentExpr *>(call->callee.get())->name;
            for (const auto &sym : known) {
                if (sym.name == name && !sym.call_return_type.empty()) {
                    return sym.call_return_type;
                }
            }
        }
        return "";
    }
    if (e->kind == nari::ExprKind::Ident) {
        const std::string &name = static_cast<const nari::IdentExpr *>(e)->name;
        for (const auto &sym : known) {
            if (sym.name == name && !sym.inferred_type.empty()) {
                return sym.inferred_type;
            }
        }
        return "";
    }
    if (e->kind == nari::ExprKind::Match) {
        const auto *me = static_cast<const nari::MatchExpr *>(e);
        std::string result;
        for (const auto &arm : me->arms) {
            std::string t = infer_return_expr_type(arm.body.get(), known, depth + 1);
            if (t.empty()) {
                return "";
            }
            if (result.empty()) {
                result = t;
            } else if (t != result) {
                return "";
            }
        }
        return result;
    }
    return "";
}

// infer a function's return type from its body
std::string infer_body_return_type(const nari::BlockStmt *body, const std::vector<SymInfo> &known) {
    if (!body) {
        return "";
    }
    std::vector<const nari::Expr *> returns;
    collect_return_exprs_stmts(body->stmts, returns);
    if (returns.empty()) {
        return "";
    }
    std::string result;
    for (const nari::Expr *e : returns) {
        std::string t = infer_return_expr_type(e, known, 0);
        if (t.empty()) {
            return "";
        }
        if (result.empty()) {
            result = t;
        } else if (t != result) {
            return "";
        }
    }
    return result;
}

int find_enclosing_scope_line(const std::vector<SymInfo> &symbols, const std::string &source_file, int cursor_line_1) {
    int enclosing_scope_line = 0;
    for (const auto &sym : symbols) {
        if (!is_scope_owner_kind(sym.kind)) {
            continue;
        }
        if (sym.source_file != source_file) {
            continue;
        }
        if (sym.line <= cursor_line_1 && sym.line > enclosing_scope_line) {
            enclosing_scope_line = sym.line;
        }
    }
    return enclosing_scope_line;
}

const SymInfo *find_symbol_in_scope(const std::vector<SymInfo> &symbols, const std::string &name, const std::string &source_file, int cursor_line_1) {
    int enclosing_scope_line = find_enclosing_scope_line(symbols, source_file, cursor_line_1);
    const SymInfo *fallback = nullptr;
    for (const auto &sym : symbols) {
        if (sym.name != name) {
            continue;
        }
        if (sym.kind == CK_Variable && sym.scope_fn_line != 0) {
            if (sym.scope_fn_line == enclosing_scope_line) {
                return &sym;
            }
            continue;
        }
        if (!fallback) {
            fallback = &sym;
        }
    }
    return fallback;
}

const ClassInfo *find_class_info(const std::vector<ClassInfo> &classes, const std::string &name) {
    for (const auto &ci : classes) {
        if (ci.name == name) {
            return &ci;
        }
    }
    return nullptr;
}

const MemberInfo *find_class_member(
    const std::vector<ClassInfo> &classes, const std::string &class_name, const std::string &member_name, bool static_only,
    std::unordered_set<std::string> &visited
) {
    if (!visited.insert(class_name).second) {
        return nullptr;
    }
    const ClassInfo *ci = find_class_info(classes, class_name);
    if (!ci) {
        return nullptr;
    }

    for (const auto &member : ci->members) {
        if (member.name == member_name && (!static_only || member.is_static)) {
            return &member;
        }
    }

    if (!ci->parent_name.empty()) {
        return find_class_member(classes, ci->parent_name, member_name, static_only, visited);
    }

    return nullptr;
}

const MemberInfo *find_class_member(const std::vector<ClassInfo> &classes, const std::string &class_name, const std::string &member_name, bool static_only) {
    std::unordered_set<std::string> visited;
    return find_class_member(classes, class_name, member_name, static_only, visited);
}

std::filesystem::path find_package_declarations(const std::string &specifier, const std::string &source_file) {
    std::filesystem::path source_dir = std::filesystem::path(source_file).parent_path();
    if (starts_with(specifier, "./") || starts_with(specifier, "../")) {
        std::filesystem::path base = source_dir / specifier;
        std::vector<std::filesystem::path> candidates;
        if (base.extension() == ".nari") {
            candidates.push_back(base.parent_path() / (base.stem().string() + ".d.nari"));
        }
        candidates.push_back(std::filesystem::path(base.string() + ".d.nari"));
        for (const auto &candidate : candidates) {
            if (std::filesystem::is_regular_file(candidate)) {
                return candidate;
            }
        }
        return {};
    }

    for (std::filesystem::path dir = source_dir; !dir.empty();) {
        std::filesystem::path candidate = dir / "nari_modules" / std::filesystem::path(specifier + ".d.nari");
        if (std::filesystem::is_regular_file(candidate)) {
            return candidate;
        }
        std::filesystem::path parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = std::move(parent);
    }
    return {};
}

bool load_package_declarations(const std::filesystem::path &path, const std::string &binding_name, SymInfo &binding, std::vector<ClassInfo> &classes) {
    std::ifstream input(path);
    if (!input) {
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    std::string default_name;
    std::vector<std::string> source_lines;
    std::istringstream lines(content);
    for (std::string line; std::getline(lines, line);) {
        source_lines.push_back(line);
        size_t marker = default_name.empty() ? line.find("// @default ") : std::string::npos;
        if (marker != std::string::npos) {
            default_name = line.substr(marker + 12);
            size_t end = default_name.find_first_of(" \t\r");
            if (end != std::string::npos) {
                default_name.resize(end);
            }
        }
    }
    if (default_name.empty()) {
        return false;
    }

    Parser::set_source_filename(path.string());
    auto result = Parser::parse_program_recovering(content, /*create_aggregator=*/false);
    if (!result.ok()) {
        return false;
    }
    for (const auto &fn : result.functions) {
        if (!fn || fn->name != default_name) {
            continue;
        }
        binding.kind = CK_Function;
        binding.inferred_type = "function";
        binding.call_return_type = fn->return_type ? fn->return_type->to_string() : infer_body_return_type(fn->body.get(), {});
        binding.detail = build_func_sig(*fn, binding_name);
        if (!binding.call_return_type.empty() && !fn->return_type && binding.detail.find(" -> ") == std::string::npos) {
            binding.detail += " -> " + binding.call_return_type;
        }
        binding.doc_comment = extract_doc_comment(source_lines, fn->line);
        break;
    }

    for (const auto &[name, declaration] : Parser::get_all_registered_classes()) {
        if (!declaration || declaration->filename != path.string() || find_class_info(classes, name)) {
            continue;
        }
        ClassInfo cls;
        cls.name = name;
        cls.line = declaration->line;
        cls.col = declaration->col;
        cls.source_file = path.string();
        cls.parent_name = declaration->parent_name;
        for (const auto &field : declaration->fields) {
            MemberInfo member;
            member.name = field.name;
            member.detail = "property " + field.name;
            member.source_file = path.string();
            member.line = field.line;
            member.col = field.col;
            member.return_type = field.type ? field.type->to_string() : "";
            if (!member.return_type.empty()) {
                member.detail += ": " + member.return_type;
            }
            member.doc_comment = extract_doc_comment(source_lines, field.line);
            cls.members.push_back(std::move(member));
        }
        for (const auto &method : declaration->methods) {
            MemberInfo member;
            member.name = method.name;
            member.detail = build_method_sig(method, declaration->name);
            member.source_file = path.string();
            member.line = method.line;
            member.col = method.col;
            member.is_method = true;
            member.is_static = method.is_static;
            member.return_type = method.return_type ? method.return_type->to_string() : infer_body_return_type(method.body.get(), {});
            if (!member.return_type.empty() && !method.return_type && member.detail.find(" -> ") == std::string::npos) {
                member.detail += " -> " + member.return_type;
            }
            for (const auto &param : method.params) {
                member.parameter_types.push_back(param.type ? param.type->to_string() : "");
            }
            member.doc_comment = extract_doc_comment(source_lines, method.line);
            cls.members.push_back(std::move(member));
        }
        classes.push_back(std::move(cls));
    }
    return binding.kind == CK_Function;
}

std::string infer_expr_type(const nari::Expr *e, const ExprInferContext &ctx) {
    std::string simple = infer_expr_type(e);
    if (!simple.empty() || !e) {
        return simple;
    }
    if (e->kind == nari::ExprKind::Member) {
        const auto *member = static_cast<const nari::MemberExpr *>(e);
        std::string receiver_type = infer_expr_type(member->object.get(), ctx);
        std::string special = unwrap_special_member_type(receiver_type, member->member);
        if (!special.empty()) {
            return special;
        }
        if (const MemberInfo *info = find_class_member(ctx.classes, receiver_type, member->member)) {
            return info->return_type;
        }
    }
    if (e->kind != nari::ExprKind::Call) {
        if (e->kind == nari::ExprKind::Ident) {
            const auto *ident = static_cast<const nari::IdentExpr *>(e);
            if (const SymInfo *sym = find_symbol_in_scope(ctx.symbols, ident->name, ctx.source_file, ctx.line)) {
                return sym->inferred_type;
            }
        }
        return "";
    }
    const auto *call = static_cast<const nari::CallExpr *>(e);
    if (call->callee && call->callee->kind == nari::ExprKind::Ident) {
        const auto *ident = static_cast<const nari::IdentExpr *>(call->callee.get());
        if (const SymInfo *sym = find_symbol_in_scope(ctx.symbols, ident->name, ctx.source_file, ctx.line)) {
            return sym->call_return_type;
        }
    }
    if (call->callee && call->callee->kind == nari::ExprKind::Member) {
        const auto *member = static_cast<const nari::MemberExpr *>(call->callee.get());
        std::string receiver_type = infer_expr_type(member->object.get(), ctx);
        std::string special = unwrap_special_member_type(receiver_type, member->member);
        if (!special.empty()) {
            return special;
        }
        if (const MemberInfo *info = find_class_member(ctx.classes, receiver_type, member->member)) {
            return info->return_type;
        }
        if (member->object && member->object->kind == nari::ExprKind::Ident) {
            const auto *obj_ident = static_cast<const nari::IdentExpr *>(member->object.get());
            if (const SymInfo *obj_sym = find_symbol_in_scope(ctx.symbols, obj_ident->name, ctx.source_file, ctx.line);
                obj_sym && obj_sym->kind == CK_Module) {
                for (const auto &sym : ctx.symbols) {
                    if (sym.source_file == obj_sym->source_file && sym.name == member->member && sym.kind != CK_Module) {
                        if (!sym.call_return_type.empty()) {
                            return sym.call_return_type;
                        }
                        if (std::string rt = detail_return_type(sym.detail); !rt.empty()) {
                            return rt;
                        }
                    }
                }
                if (starts_with(obj_sym->source_file, "<std>/")) {
                    const std::string &src = nari_std_module_source(obj_sym->source_file.substr(6));
                    std::istringstream ss(src);
                    std::string line;
                    const std::string prefix = "export func " + member->member + "(";
                    while (std::getline(ss, line)) {
                        line = trim_lsp_type(line);
                        if (!starts_with(line, prefix)) {
                            continue;
                        }
                        size_t brace = line.rfind('{');
                        if (brace != std::string::npos) {
                            line = trim_lsp_type(line.substr(0, brace));
                        }
                        if (std::string rt = detail_return_type(line); !rt.empty()) {
                            return rt;
                        }
                    }
                }
            }
        }
    }
    return "";
}

std::string resolve_receiver_class_name(const ExprInferContext &ctx, const std::string &receiver) {
    if (receiver == "this") {
        int enclosing_scope_line = find_enclosing_scope_line(ctx.symbols, ctx.source_file, ctx.line);
        for (const auto &sym : ctx.symbols) {
            if (sym.kind == CK_Method && sym.source_file == ctx.source_file && sym.line == enclosing_scope_line && !sym.owner_class.empty()) {
                return sym.owner_class;
            }
        }
        return "";
    }

    if (find_class_info(ctx.classes, receiver)) {
        return receiver;
    }

    const SymInfo *receiver_sym = find_symbol_in_scope(ctx.symbols, receiver, ctx.source_file, ctx.line);
    if (!receiver_sym) {
        return "";
    }
    std::string type_name = receiver_sym->inferred_type;
    size_t generic = type_name.find('<');
    if (generic != std::string::npos) {
        type_name.resize(generic);
    }
    if (type_name.size() >= 2 && type_name.substr(type_name.size() - 2) == "[]") {
        type_name.resize(type_name.size() - 2);
    }
    return type_name;
}

std::string build_function_expr_sig(const std::string &name, const nari::FunctionExpr *fn) {
    std::string s = "func " + name + "(";
    for (size_t i = 0; i < fn->params.size(); ++i) {
        if (i) {
            s += ", ";
        }
        const auto &p = fn->params[i];
        if (p.is_rest) {
            s += "...";
        }
        s += p.name;
        if (p.type) {
            s += ": " + p.type->to_string();
        }
    }
    s += ")";
    if (fn->return_type) {
        s += " -> " + fn->return_type->to_string();
    }
    return s;
}

std::vector<SymInfo> collect_object_literal_members(const nari::ObjectLiteralExpr *object_expr) {
    std::vector<SymInfo> members;
    if (!object_expr) {
        return members;
    }

    for (const auto &[key, value] : object_expr->entries) {
        if (key.empty()) {
            continue;
        }

        SymInfo member;
        member.name = key;
        member.line = value ? value->line : 0;
        member.col = value ? value->col : 0;

        if (value && value->kind == nari::ExprKind::Function) {
            member.kind = CK_Method;
            const auto *fe = static_cast<const nari::FunctionExpr *>(value.get());
            member.detail = build_function_expr_sig(key, fe);
            std::string rt = fe->return_type ? fe->return_type->to_string() : infer_body_return_type(fe->body.get(), {});
            if (!rt.empty()) {
                member.call_return_type = rt;
                if (!fe->return_type && member.detail.find(" -> ") == std::string::npos) {
                    member.detail += " -> " + rt;
                }
            }
        } else {
            member.kind = CK_Property;
            std::string value_type = infer_expr_type(value.get());
            member.detail = value_type.empty() ? "property " + key : "property " + key + ": " + value_type;
        }

        members.push_back(std::move(member));
    }

    return members;
}

const ObjectLiteralInfo *find_object_literal_info(
    const std::vector<ObjectLiteralInfo> &infos, const std::vector<SymInfo> &symbols, const std::string &receiver, const std::string &source_file,
    int cursor_line_1
) {
    const SymInfo *receiver_sym = find_symbol_in_scope(symbols, receiver, source_file, cursor_line_1);
    if (receiver_sym) {
        for (const auto &info : infos) {
            if (info.name != receiver || info.source_file != receiver_sym->source_file) {
                continue;
            }
            if (info.scope_fn_line != receiver_sym->scope_fn_line) {
                continue;
            }
            if (info.decl_line == receiver_sym->line) {
                return &info;
            }
        }
    }

    const int enclosing_scope_line = find_enclosing_scope_line(symbols, source_file, cursor_line_1);
    const ObjectLiteralInfo *fallback = nullptr;
    for (const auto &info : infos) {
        if (info.name != receiver || info.source_file != source_file) {
            continue;
        }
        if (info.scope_fn_line != enclosing_scope_line) {
            continue;
        }
        if (info.decl_line > cursor_line_1) {
            continue;
        }
        if (!fallback || info.decl_line > fallback->decl_line) {
            fallback = &info;
        }
    }
    return fallback;
}

void walk_stmts(
    const std::vector<nari::StmtPtr> &stmts, std::vector<SymInfo> &out, const StringMap &ns_to_path, const std::vector<std::string> &source_lines,
    int scope_fn_line, std::vector<ObjectLiteralInfo> *object_literals, std::vector<ClassInfo> *classes, const std::string &source_file,
    const nari::TypeCheckInfo *type_info
) {
    auto declared_type = [&](const nari::Stmt *node, const std::string &name) -> std::string {
        if (!type_info || !node || name.empty()) {
            return "";
        }
        auto sit = type_info->declarations.find(node);
        if (sit == type_info->declarations.end()) {
            return "";
        }
        auto nit = sit->second.find(name);
        if (nit == sit->second.end()) {
            return "";
        }
        return nit->second;
    };
    for (const auto &sptr : stmts) {
        if (!sptr) {
            continue;
        }
        const nari::Stmt *s = sptr.get();

        if (s->stmt_kind == nari::StmtKind::Expr && classes) {
            const auto *expr_stmt = static_cast<const nari::ExprStmt *>(s);
            if (expr_stmt->expr && expr_stmt->expr->kind == nari::ExprKind::Call) {
                const auto *call = static_cast<const nari::CallExpr *>(expr_stmt->expr.get());
                const MemberInfo *called_member = nullptr;
                if (call->callee && call->callee->kind == nari::ExprKind::Member) {
                    const auto *member = static_cast<const nari::MemberExpr *>(call->callee.get());
                    std::string receiver_type = infer_expr_type(member->object.get(), ExprInferContext{ out, *classes, source_file, s->line });
                    called_member = find_class_member(*classes, receiver_type, member->member);
                }
                if (called_member && !called_member->parameter_types.empty()) {
                    for (size_t i = 0; i < call->args.size(); ++i) {
                        const auto *arg = call->args[i].get();
                        if (!arg || arg->kind != nari::ExprKind::Function) {
                            continue;
                        }
                        size_t parameter_index = std::min(i, called_member->parameter_types.size() - 1);
                        std::string callback_type = called_member->parameter_types[parameter_index];
                        if (callback_type.size() >= 2 && callback_type.substr(callback_type.size() - 2) == "[]") {
                            callback_type.resize(callback_type.size() - 2);
                        }
                        size_t generic = callback_type.find('<');
                        if (generic != std::string::npos) {
                            callback_type.resize(generic);
                        }
                        const MemberInfo *call_signature = find_class_member(*classes, callback_type, "call");
                        if (!call_signature) {
                            continue;
                        }

                        const auto *fn = static_cast<const nari::FunctionExpr *>(arg);
                        SymInfo scope_owner{ "", "callback", CK_Function, fn->line, fn->col, source_file };
                        out.push_back(std::move(scope_owner));
                        for (size_t p = 0; p < fn->params.size(); ++p) {
                            const auto &param = fn->params[p];
                            SymInfo param_info;
                            param_info.name = param.name;
                            param_info.detail = "(parameter) " + param.name;
                            param_info.kind = CK_Variable;
                            param_info.line = fn->line;
                            param_info.col = fn->col;
                            param_info.source_file = source_file;
                            param_info.scope_fn_line = fn->line;
                            if (p < call_signature->parameter_types.size()) {
                                param_info.inferred_type = call_signature->parameter_types[p];
                                param_info.detail += ": " + param_info.inferred_type;
                            }
                            out.push_back(std::move(param_info));
                        }
                        if (fn->body) {
                            walk_stmts(fn->body->stmts, out, ns_to_path, source_lines, fn->line, object_literals, classes, source_file, type_info);
                        }
                    }
                }
            }
        } else if (s->stmt_kind == nari::StmtKind::VarDecl) {
            const auto *vd = static_cast<const nari::VarDeclStmt *>(s);
            if (vd->destructure_kind == nari::DestructureKind::None) {
                if (!vd->name.empty()) {
                    // Detect import bindings: let X = __module_namespace_N__
                    bool is_import = false;
                    std::string import_detail;
                    std::string import_source_path;
                    if (vd->initializerExpr && vd->initializerExpr->kind == nari::ExprKind::Ident) {
                        const auto *ie = static_cast<const nari::IdentExpr *>(vd->initializerExpr.get());
                        if (starts_with(ie->name, "__module_namespace_")) {
                            auto it = ns_to_path.find(ie->name);
                            if (it != ns_to_path.end()) {
                                import_source_path = it->second; // full filesystem path
                                // Extract just the filename for the display label
                                std::string fname = it->second;
                                auto slash = fname.find_last_of("/\\");
                                if (slash != std::string::npos) {
                                    fname = fname.substr(slash + 1);
                                }
                                import_detail = "module \"" + fname + "\"";
                                is_import = true;
                            }
                        }
                    }

                    int decl_col = resolve_identifier_col(source_lines, vd->name, s->line, s->col, (s->col > 1) ? static_cast<size_t>(s->col - 1) : 0u);

                    if (is_import) {
                        out.push_back({ vd->name, import_detail, CK_Module, s->line, decl_col, import_source_path });
                    } else {
                        std::string itype = vd->type ? vd->type->to_string() : declared_type(s, vd->name);
                        if (!vd->type && (itype.empty() || itype == "any")) {
                            std::string inferred = classes ? infer_expr_type(vd->initializerExpr.get(), ExprInferContext{ out, *classes, source_file, s->line })
                                                           : infer_expr_type(vd->initializerExpr.get());
                            if (!inferred.empty()) {
                                itype = std::move(inferred);
                            }
                        }
                        std::string det;
                        if (!itype.empty()) {
                            det = (vd->is_global ? "global " : "") + itype + " " + vd->name;
                        } else {
                            det = vd->is_global ? "global variable" : "variable";
                        }
                        SymInfo si{ vd->name, det, CK_Variable, s->line, decl_col, source_file };
                        si.scope_fn_line = scope_fn_line;
                        si.inferred_type = itype;
                        if (vd->initializerExpr && vd->initializerExpr->kind == nari::ExprKind::Member) {
                            const auto *member = static_cast<const nari::MemberExpr *>(vd->initializerExpr.get());
                            if (member->object && member->object->kind == nari::ExprKind::Ident) {
                                const auto *namespace_ident = static_cast<const nari::IdentExpr *>(member->object.get());
                                auto import = ns_to_path.find(namespace_ident->name);
                                if (import != ns_to_path.end()) {
                                    si.import_source_file = import->second;
                                    si.import_export_name = member->member;
                                }
                            }
                        }
                        if (classes && vd->initializerExpr && vd->initializerExpr->kind == nari::ExprKind::Call) {
                            const auto *call = static_cast<const nari::CallExpr *>(vd->initializerExpr.get());
                            if (call->callee && call->callee->kind == nari::ExprKind::Ident &&
                                static_cast<const nari::IdentExpr *>(call->callee.get())->name == "require" && !call->args.empty() && call->args[0] &&
                                call->args[0]->kind == nari::ExprKind::String) {
                                const auto *arg = static_cast<const nari::StringExpr *>(call->args[0].get());
                                std::filesystem::path declarations = find_package_declarations(arg->value, source_file);
                                if (!declarations.empty()) {
                                    load_package_declarations(declarations, vd->name, si, *classes);
                                }
                            }
                        }
                        out.push_back(std::move(si));

                        if (object_literals && vd->initializerExpr && vd->initializerExpr->kind == nari::ExprKind::ObjectLiteral) {
                            ObjectLiteralInfo info;
                            info.name = vd->name;
                            info.decl_line = s->line;
                            info.scope_fn_line = scope_fn_line;
                            info.source_file = source_file;
                            info.members = collect_object_literal_members(static_cast<const nari::ObjectLiteralExpr *>(vd->initializerExpr.get()));
                            std::vector<std::string> std_module_lines;
                            if (starts_with(source_file, "<std>/")) {
                                std_module_lines = lsp_split_lines(nari_std_module_source(source_file.substr(6)));
                            }
                            for (auto &member : info.members) {
                                member.source_file = source_file;
                                if (member.line > 0 && member.line <= static_cast<int>(std_module_lines.size())) {
                                    const std::string &line = std_module_lines[member.line - 1];
                                    const size_t key_col = line.rfind(member.name + ":", static_cast<size_t>(std::max(0, member.col - 1)));
                                    if (key_col != std::string::npos) {
                                        member.col = static_cast<int>(key_col + 1);
                                    }
                                    if (member.doc_comment.empty()) {
                                        member.doc_comment = extract_doc_comment(std_module_lines, member.line);
                                    }
                                }
                            }
                            object_literals->push_back(std::move(info));
                        }
                    }
                }
            } else if (vd->destructure_kind == nari::DestructureKind::Array) {
                for (const auto &nm : vd->array_names) {
                    if (!nm.empty()) {
                        int decl_col = resolve_identifier_col(source_lines, nm, s->line, s->col, (s->col > 1) ? static_cast<size_t>(s->col - 1) : 0u);
                        std::string itype = declared_type(s, nm);
                        SymInfo si{ nm, itype.empty() ? "variable" : itype + " " + nm, CK_Variable, s->line, decl_col, source_file };
                        si.scope_fn_line = scope_fn_line;
                        si.inferred_type = itype;
                        out.push_back(std::move(si));
                    }
                }
            } else {
                for (const auto &[key, local] : vd->object_bindings) {
                    (void)key;
                    if (!local.empty()) {
                        int decl_col = resolve_identifier_col(source_lines, local, s->line, s->col, (s->col > 1) ? static_cast<size_t>(s->col - 1) : 0u);
                        std::string itype = declared_type(s, local);
                        SymInfo si{ local, itype.empty() ? "variable" : itype + " " + local, CK_Variable, s->line, decl_col, source_file };
                        si.scope_fn_line = scope_fn_line;
                        si.inferred_type = itype;
                        out.push_back(std::move(si));
                    }
                }
            }

        } else if (s->stmt_kind == nari::StmtKind::ForEach) {
            const auto *fe = static_cast<const nari::ForEachStmt *>(s);
            if (!fe->var.empty()) {
                int decl_col = resolve_identifier_col(source_lines, fe->var, s->line, s->col, (s->col > 1) ? static_cast<size_t>(s->col - 1) : 0u);
                std::string itype = declared_type(s, fe->var);
                SymInfo si{ fe->var, itype.empty() ? "variable" : itype + " " + fe->var, CK_Variable, s->line, decl_col, source_file };
                si.scope_fn_line = scope_fn_line;
                si.inferred_type = itype;
                out.push_back(std::move(si));
            }
            if (!fe->val_var.empty()) {
                int decl_col = resolve_identifier_col(source_lines, fe->val_var, s->line, s->col, (s->col > 1) ? static_cast<size_t>(s->col - 1) : 0u);
                std::string itype = declared_type(s, fe->val_var);
                SymInfo si{ fe->val_var, itype.empty() ? "variable" : itype + " " + fe->val_var, CK_Variable, s->line, decl_col, source_file };
                si.scope_fn_line = scope_fn_line;
                si.inferred_type = itype;
                out.push_back(std::move(si));
            }
            if (fe->body && fe->body->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(fe->body.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }

        } else if (s->stmt_kind == nari::StmtKind::Block) {
            walk_stmts(static_cast<const nari::BlockStmt *>(s)->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes, source_file, type_info);

        } else if (s->stmt_kind == nari::StmtKind::If) {
            const auto *is = static_cast<const nari::IfStmt *>(s);
            if (is->then_branch && is->then_branch->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(is->then_branch.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }
            if (is->else_branch && is->else_branch->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(is->else_branch.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }

        } else if (s->stmt_kind == nari::StmtKind::While) {
            const auto *ws = static_cast<const nari::WhileStmt *>(s);
            if (ws->body && ws->body->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(ws->body.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }

        } else if (s->stmt_kind == nari::StmtKind::For) {
            const auto *fs = static_cast<const nari::ForStmt *>(s);
            if (fs->init && fs->init->stmt_kind == nari::StmtKind::VarDecl) {
                const auto *vd = static_cast<const nari::VarDeclStmt *>(fs->init.get());
                if (!vd->name.empty()) {
                    int decl_col = resolve_identifier_col(source_lines, vd->name, vd->line, vd->col, (vd->col > 1) ? static_cast<size_t>(vd->col - 1) : 0u);
                    std::string itype = vd->type ? vd->type->to_string() : declared_type(fs->init.get(), vd->name);
                    SymInfo si{ vd->name, itype.empty() ? "variable" : itype + " " + vd->name, CK_Variable, vd->line, decl_col, source_file };
                    si.scope_fn_line = scope_fn_line;
                    si.inferred_type = itype;
                    out.push_back(std::move(si));
                }
            }
            if (fs->body && fs->body->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(fs->body.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }
        } else if (s->stmt_kind == nari::StmtKind::Switch) {
            const auto *ss = static_cast<const nari::SwitchStmt *>(s);
            for (const auto &c : ss->cases) {
                if (c.body && c.body->stmt_kind == nari::StmtKind::Block) {
                    walk_stmts(
                        static_cast<const nari::BlockStmt *>(c.body.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                        source_file, type_info
                    );
                }
            }
            if (ss->default_body && ss->default_body->stmt_kind == nari::StmtKind::Block) {
                walk_stmts(
                    static_cast<const nari::BlockStmt *>(ss->default_body.get())->stmts, out, ns_to_path, source_lines, scope_fn_line, object_literals, classes,
                    source_file, type_info
                );
            }
        }
    }
}

std::vector<SymInfo> collect_symbols(
    const FuncList &funcs, const std::string &doc_filename, const std::vector<std::string> &source_lines, std::vector<ObjectLiteralInfo> *object_literals,
    std::vector<ClassInfo> *classes, const nari::TypeCheckInfo *type_info
) {
    std::vector<SymInfo> out;

    // Build reverse map: namespace global name -> source file path
    // so walk_stmts can detect import bindings.
    StringMap ns_to_path;
    for (const auto &[path, ns_name] : Parser::get_module_namespace_registry()) {
        ns_to_path[ns_name] = path;
    }

    for (const auto &fn : funcs) {
        if (!fn) {
            continue;
        }
        // skip the auto-generated aggregator wrapper
        const bool is_top_level = fn->name.empty() || fn->name == "__top_level__" || starts_with(fn->name, top_level_pfx);
        if (is_top_level) {
            // Walk body for top-level let/global declarations and tag them with
            // their source file so goto-def can navigate to them.
            if (fn->body) {
                size_t before = out.size();
                walk_stmts(fn->body->stmts, out, ns_to_path, source_lines, 0, object_literals, classes, fn->filename, type_info);
                for (size_t j = before; j < out.size(); ++j) {
                    if (out[j].source_file.empty()) {
                        out[j].source_file = fn->filename;
                    }
                }
            }
            continue;
        }
        // Skip internal __module_namespace_N__ accessor functions
        if (starts_with(fn->name, "__module_namespace_")) {
            continue;
        }

        // De-mangle exported function names: __module_export_N__originalName -> originalName
        // The parser renames exported functions to these internal aliases; we add both so
        // that hovering the original name (e.g. `add`) resolves correctly.
        std::string display_name = fn->name;
        static const std::string export_prefix = "__module_export_";
        if (starts_with(fn->name, export_prefix)) {
            // format: __module_export_N__name, find the second __ after the prefix+digits
            size_t num_end = export_prefix.size();
            while (num_end < fn->name.size() && std::isdigit(static_cast<unsigned char>(fn->name[num_end]))) {
                ++num_end;
            }
            if (num_end + 2 < fn->name.size() && fn->name[num_end] == '_' && fn->name[num_end + 1] == '_') {
                display_name = fn->name.substr(num_end + 2);
            }
        }

        int fn_col = resolve_identifier_col(source_lines, display_name, fn->line, fn->col, (fn->col > 1) ? static_cast<size_t>(fn->col - 1) : 0u);
        out.push_back({ display_name, build_func_sig(*fn, display_name), CK_Function, fn->line, fn_col, fn->filename });
        // infer the return type from the body so call-site completion (x().<member>) knows the result type.
        if (!fn->is_enum_ctor) {
            std::string rt = fn->return_type ? fn->return_type->to_string() : infer_body_return_type(fn->body.get(), out);
            if (!rt.empty()) {
                out.back().call_return_type = rt;
                if (!fn->return_type && out.back().detail.find(" -> ") == std::string::npos) {
                    out.back().detail += " -> " + rt;
                }
            }
        }
        // Walk body for locals, always for non-mangled functions and exported functions defined in the current document.
        const bool is_local_def = (display_name == fn->name) || (!doc_filename.empty() && fn->filename == doc_filename);
        if (is_local_def) {
            size_t fn_param_search_from = 0;
            if (fn->line >= 1 && fn->line <= static_cast<int>(source_lines.size())) {
                const std::string &sig = source_lines[fn->line - 1];
                size_t paren = sig.find('(');
                fn_param_search_from = (paren == std::string::npos) ? 0u : paren;
            }
            // Emit parameters as scoped variables so hover and goto-def work on them
            for (const auto &param : fn->params) {
                if (param.name.empty()) {
                    continue;
                }
                std::string param_detail = "(parameter) ";
                if (param.is_rest) {
                    param_detail += "...";
                }
                param_detail += param.name;
                if (param.type) {
                    param_detail += ": " + param.type->to_string();
                }
                SymInfo paramInfo;
                paramInfo.name = param.name;
                paramInfo.detail = param_detail;
                paramInfo.kind = CK_Variable;
                paramInfo.line = fn->line;
                paramInfo.col = resolve_identifier_col(source_lines, param.name, fn->line, fn_col, fn_param_search_from);
                paramInfo.source_file = fn->filename;
                paramInfo.scope_fn_line = fn->line;
                paramInfo.inferred_type = infer_annotation_type(param.type.get());
                out.push_back(std::move(paramInfo));
            }
            if (fn->body) {
                walk_stmts(fn->body->stmts, out, ns_to_path, source_lines, fn->line, object_literals, classes, fn->filename, type_info);
            }
        }
    }

    // Native std modules have no parsed functions. Add their exports as
    // symbols so hover and completion can see the members.
    for (const auto &[path, ns_name] : Parser::get_module_namespace_registry()) {
        (void)ns_name;
        if (!starts_with(path, "<std>/")) {
            continue;
        }
        const std::string mod_name = path.substr(6);
        const auto &exports = native_module_exports(nari::module_origin_for_std_name(mod_name));
        if (exports.empty()) {
            continue;
        }
        const std::string &src = nari_std_module_source(mod_name);
        std::vector<std::string> decl_lines = lsp_split_lines(src);
        auto trim_line = [](std::string s) {
            size_t b = s.find_first_not_of(" \t\r");
            if (b == std::string::npos) {
                return std::string();
            }
            size_t e = s.find_last_not_of(" \t\r");
            return s.substr(b, e - b + 1);
        };
        for (const auto &e : exports) {
            SymInfo si;
            si.name = e.name;
            si.kind = e.is_constant ? CK_Field : CK_Function;
            si.source_file = path;
            for (int li = 0; li < static_cast<int>(decl_lines.size()); li++) {
                std::string line = trim_line(decl_lines[li]);
                if (line.rfind("export", 0) != 0) {
                    continue;
                }
                size_t name_at = line.find(e.name);
                if (name_at == std::string::npos) {
                    continue;
                }
                size_t after = name_at + std::string(e.name).size();
                if (after < line.size() && line[after] != '(' && line[after] != ' ' && line[after] != '=') {
                    continue;
                }
                si.line = li + 1;
                si.col = static_cast<int>(decl_lines[li].find(e.name)) + 1;
                std::string det = trim_line(line.substr(6));
                if (det.size() >= 2 && det.compare(det.size() - 2, 2, "{}") == 0) {
                    det = trim_line(det.substr(0, det.size() - 2));
                }
                if (!det.empty() && det.back() == '{') {
                    det = trim_line(det.substr(0, det.size() - 1));
                }
                if (!det.empty() && det.back() == '=') {
                    det = trim_line(det.substr(0, det.size() - 1));
                }
                si.detail = det;
                si.doc_comment = extract_doc_comment(decl_lines, si.line);
                break;
            }
            if (si.detail.empty()) {
                si.detail = e.is_constant ? e.name : "func " + std::string(e.name) + "()";
            }
            out.push_back(std::move(si));
        }
    }

    for (const auto &[name, cd] : Parser::get_all_registered_classes()) {
        if (!cd) {
            continue;
        }

        for (const auto &method : cd->methods) {
            SymInfo method_info{
                method.name,
                build_method_sig(method, cd->name),
                CK_Method,
                method.line,
                resolve_identifier_col(source_lines, method.name, method.line, method.col, (method.col > 1) ? static_cast<size_t>(method.col - 1) : 0u),
                method.filename.empty() ? cd->filename : method.filename
            };
            method_info.owner_class = cd->name;
            {
                std::string rt = method.return_type ? method.return_type->to_string() : infer_body_return_type(method.body.get(), out);
                if (!rt.empty()) {
                    method_info.call_return_type = rt;
                    if (!method.return_type && method_info.detail.find(" -> ") == std::string::npos) {
                        method_info.detail += " -> " + rt;
                    }
                }
            }
            out.push_back(std::move(method_info));

            for (const auto &param : method.params) {
                if (param.name.empty()) {
                    continue;
                }
                std::string param_detail = "(parameter) ";
                if (param.is_rest) {
                    param_detail += "...";
                }
                param_detail += param.name;
                if (param.type) {
                    param_detail += ": " + param.type->to_string();
                }

                SymInfo param_info{ param.name,
                                    param_detail,
                                    CK_Variable,
                                    method.line,
                                    resolve_identifier_col(
                                        source_lines, param.name, method.line, method.col,
                                        [&source_lines, &method]() -> size_t {
                                            if (method.line < 1 || method.line > static_cast<int>(source_lines.size())) {
                                                return 0u;
                                            }
                                            const std::string &sig = source_lines[method.line - 1];
                                            size_t paren = sig.find('(');
                                            return paren == std::string::npos ? 0u : paren;
                                        }()
                                    ),
                                    method.filename.empty() ? cd->filename : method.filename };
                param_info.scope_fn_line = method.line;
                param_info.inferred_type = infer_annotation_type(param.type.get());
                out.push_back(std::move(param_info));
            }

            if (method.body) {
                walk_stmts(
                    method.body->stmts, out, ns_to_path, source_lines, method.line, object_literals, classes,
                    method.filename.empty() ? cd->filename : method.filename, type_info
                );
            }
        }
    }

    // Types from the parser registry
    for (const auto &[name, tdecl] : Parser::get_all_registered_types()) {
        if (!tdecl || Parser::is_registered_class(name)) {
            continue; // classes handled below
        }
        if (tdecl->is_alias()) {
            out.push_back({ name, "type " + name + " = " + tdecl->alias_target->to_string(), CK_Struct, tdecl->line, tdecl->col, tdecl->filename });
        } else {
            std::string detail = (tdecl->kind == nari::TypeDeclKind::Union ? "union " : "type ") + name;
            if (!tdecl->generic_params.empty()) {
                detail += "<";
                for (size_t i = 0; i < tdecl->generic_params.size(); ++i) {
                    if (i) {
                        detail += ", ";
                    }
                    detail += tdecl->generic_params[i];
                }
                detail += ">";
            }
            out.push_back({ name, detail, CK_Struct, tdecl->line, tdecl->col, tdecl->filename });
        }
    }

    // Enums from the parser registry
    for (const auto &[name, edecl] : Parser::get_all_registered_enums()) {
        if (!edecl) {
            continue;
        }
        out.push_back({ name, "enum " + name, CK_Enum, edecl->line, edecl->col, edecl->filename });
    }

    if (object_literals) {
        const size_t original_count = object_literals->size();
        for (const auto &sym : out) {
            if (sym.import_source_file.empty()) {
                continue;
            }
            for (size_t i = 0; i < original_count; ++i) {
                const auto &object = (*object_literals)[i];
                if (object.name == sym.import_export_name && object.source_file == sym.import_source_file) {
                    ObjectLiteralInfo alias = object;
                    alias.name = sym.name;
                    alias.decl_line = sym.line;
                    alias.scope_fn_line = sym.scope_fn_line;
                    alias.source_file = sym.source_file;
                    object_literals->push_back(std::move(alias));
                    break;
                }
            }
        }
    }
    return out;
}

std::vector<ClassInfo> collect_classes() {
    std::vector<ClassInfo> result;
    for (const auto &[name, cd] : Parser::get_all_registered_classes()) {
        if (!cd) {
            continue;
        }

        ClassInfo ci;
        ci.name = name;
        ci.line = cd->line;
        ci.col = cd->col;
        ci.source_file = cd->filename;
        ci.parent_name = cd->parent_name;

        for (const auto &f : cd->fields) {
            MemberInfo m;
            m.name = f.name;
            m.detail = f.type ? f.type->to_string() : "";
            m.line = f.line;
            m.col = f.col;
            m.source_file = f.filename.empty() ? cd->filename : f.filename;
            m.is_method = false;
            m.is_static = f.is_static;
            ci.members.push_back(std::move(m));
        }
        for (const auto &meth : cd->methods) {
            MemberInfo m;
            m.name = meth.name;
            m.detail = build_method_sig(meth, cd->name);
            m.line = meth.line;
            m.col = meth.col;
            m.source_file = meth.filename.empty() ? cd->filename : meth.filename;
            m.is_method = true;
            m.is_static = meth.is_static;
            for (const auto &param : meth.params) {
                m.parameter_types.push_back(param.type ? param.type->to_string() : "");
            }
            m.return_type = meth.return_type ? meth.return_type->to_string() : infer_body_return_type(meth.body.get(), {});
            if (!m.return_type.empty() && !meth.return_type && m.detail.find(" -> ") == std::string::npos) {
                m.detail += " -> " + m.return_type;
            }
            ci.members.push_back(std::move(m));
        }
        result.push_back(std::move(ci));
    }
    return result;
}

#endif // DISABLE_PARSER

//  Shared text / semantic-token helpers
// Split text into lines, stripping trailing \r from each line.
std::vector<std::string> lsp_split_lines(const std::string &text) {
    std::vector<std::string> lines;
    size_t start = 0;
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            size_t end = i;
            if (end > start && text[end - 1] == '\r') {
                --end;
            }
            lines.push_back(text.substr(start, end - start));
            start = i + 1;
        }
    }
    return lines;
}

// Find 1-based column of `word` as a whole identifier in `src_line`,
// starting at 0-based byte offset `from`.  Returns -1 if not found.
int lsp_find_word_col(const std::string &src_line, const std::string &word, size_t from) {
    auto is_id = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    size_t pos = from;
    while ((pos = src_line.find(word, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || !is_id(src_line[pos - 1]);
        size_t rend = pos + word.size();
        bool right_ok = (rend >= src_line.size()) || !is_id(src_line[rend]);
        if (left_ok && right_ok) {
            return static_cast<int>(pos) + 1; // 1-based
        }
        ++pos;
    }
    return -1;
}

// Text utilities

// Extracts the identifier token that overlaps with 0-based (line0, col0).
// Returns {token, start_col}.
std::pair<std::string, int> word_at(const std::string &text, int line0, int col0) {
    std::istringstream ss(text);
    std::string ln;
    int cur = 0;
    while (std::getline(ss, ln)) {
        if (cur == line0) {
            break;
        }
        ++cur;
    }
    if (cur != line0 || col0 < 0 || col0 > static_cast<int>(ln.size())) {
        return { "", col0 };
    }

    // identifier chars: [A-Za-z0-9_]
    auto is_ident = [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '_'; };

    int start = col0;
    while (start > 0 && is_ident(ln[start - 1])) {
        --start;
    }
    int end2 = col0;
    while (end2 < static_cast<int>(ln.size()) && is_ident(ln[end2])) {
        ++end2;
    }
    return { ln.substr(start, end2 - start), start };
}

// Scan backward from `sym_line_1based - 1` collecting consecutive // lines.
// Returns the comment text (newline-joined), or empty string if none.
std::string extract_doc_comment(const std::vector<std::string> &lines, int sym_line_1based) {
    if (sym_line_1based <= 1 || sym_line_1based > static_cast<int>(lines.size())) {
        return {};
    }

    std::vector<std::string> comment_lines;
    for (int i = sym_line_1based - 2; i >= 0; --i) {
        std::string_view sv = lines[i];
        size_t p = 0;
        while (p < sv.size() && (sv[p] == ' ' || sv[p] == '\t')) {
            ++p;
        }
        sv = sv.substr(p);
        if (sv.empty()) {
            break;
        }

        std::string_view content;
        if (starts_with(sv, "//")) {
            content = sv.substr(2);
        } else {
            break;
        }
        if (!content.empty() && content[0] == ' ') {
            content.remove_prefix(1);
        }
        comment_lines.emplace_back(content);
    }

    std::reverse(comment_lines.begin(), comment_lines.end());
    std::string result;
    for (size_t i = 0; i < comment_lines.size(); ++i) {
        if (i) {
            result += '\n';
        }
        result += comment_lines[i];
    }
    return result;
}

std::string extract_doc_comment(const std::string &text, int sym_line_1based) {
    if (sym_line_1based <= 1) {
        return {};
    }

    // Collect line-start offsets up to sym_line_1based lines
    std::vector<size_t> starts;
    starts.push_back(0);
    for (size_t i = 0; i < text.size() && static_cast<int>(starts.size()) < sym_line_1based; ++i) {
        if (text[i] == '\n') {
            starts.push_back(i + 1);
        }
    }

    auto get_line = [&](int idx) -> std::string_view {
        if (idx < 0 || idx >= static_cast<int>(starts.size())) {
            return {};
        }
        size_t s = starts[idx];
        size_t e = (idx + 1 < static_cast<int>(starts.size()) ? starts[idx + 1] : text.size());
        if (e > s && text[e - 1] == '\n') {
            --e;
        }
        if (e > s && text[e - 1] == '\r') {
            --e;
        }
        return { text.data() + s, e - s };
    };

    std::vector<std::string> comment_lines;
    for (int i = sym_line_1based - 2; i >= 0; --i) {
        std::string_view sv = get_line(i);
        size_t p = 0;
        while (p < sv.size() && (sv[p] == ' ' || sv[p] == '\t')) {
            ++p;
        }
        sv = sv.substr(p);
        if (sv.empty()) {
            break;
        }
        std::string_view content;
        if (starts_with(sv, "///")) {
            content = sv.substr(3);
            if (!content.empty() && content[0] == ' ') {
                content = content.substr(1);
            }
        } else if (starts_with(sv, "//")) {
            content = sv.substr(2);
            if (!content.empty() && content[0] == ' ') {
                content = content.substr(1);
            }
        } else {
            break;
        }
        comment_lines.push_back(std::string(content));
    }
    if (comment_lines.empty()) {
        return {};
    }
    std::reverse(comment_lines.begin(), comment_lines.end());
    std::string result;
    for (size_t i = 0; i < comment_lines.size(); ++i) {
        if (i) {
            result += '\n';
        }
        result += comment_lines[i];
    }
    return result;
}

// If the word starting at `word_start` in line `line0` is preceded by "identifier.",
// returns that identifier (the receiver). Otherwise returns "".
std::string receiver_at(const std::string &text, int line0, int word_start) {
    if (word_start <= 1) {
        return {};
    }
    std::istringstream ss(text);
    std::string ln;
    int cur = 0;
    while (std::getline(ss, ln)) {
        if (cur == line0) {
            break;
        }
        ++cur;
    }
    if (cur != line0 || word_start - 1 >= static_cast<int>(ln.size())) {
        return {};
    }
    if (ln[word_start - 1] != '.') {
        return {};
    }
    auto is_ident = [](char c) { return isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    int recv_end = word_start - 1; // index of '.'
    if (recv_end <= 0 || !is_ident(ln[recv_end - 1])) {
        return {};
    }
    int recv_start = recv_end - 1;
    while (recv_start > 0 && is_ident(ln[recv_start - 1])) {
        --recv_start;
    }
    return ln.substr(recv_start, recv_end - recv_start);
}

// If the cursor is inside a string literal on an import line, returns the
// unquoted specifier and fills start_col/end_col (0-based, columns of the
// opening and closing quotes).  Returns "" if not on an import string.
std::string import_string_at(const std::string &text, int line0, int col0, int &out_start, int &out_end) {
    std::istringstream ss(text);
    std::string ln;
    int cur = 0;
    while (std::getline(ss, ln)) {
        if (cur == line0) {
            break;
        }
        ++cur;
    }
    if (cur != line0) {
        return {};
    }

    // Must look like an import statement
    bool has_import = (ln.find("import") != std::string::npos);
    if (!has_import) {
        return {};
    }

    // Scan for all "..." string literals in the line
    for (int i = 0; i < static_cast<int>(ln.size()); ++i) {
        if (ln[i] != '"') {
            continue;
        }
        int str_start = i; // position of opening quote
        int j = i + 1;
        while (j < static_cast<int>(ln.size()) && ln[j] != '"') {
            if (ln[j] == '\\') {
                ++j; // skip escape
            }
            ++j;
        }
        if (j >= static_cast<int>(ln.size())) {
            break;
        }
        int str_end = j; // position of closing quote
        // Check if cursor falls within (or on the quotes)
        if (col0 >= str_start && col0 <= str_end) {
            out_start = str_start;
            out_end = str_end;
            return ln.substr(str_start + 1, str_end - str_start - 1);
        }
        i = j; // advance past the closing quote
    }
    return {};
}

// Converts a filesystem path to a file:// URI.
std::string path_to_uri(const std::filesystem::path &p) {
    std::string s = p.generic_string();
    if (starts_with(s, "<std>/")) {
        const std::filesystem::path file = lsp_std_module_file(s.substr(6));
        if (file.empty()) {
            return {};
        }
        s = file.string();
    }
    // Replace backslashes on Windows
    for (char &c : s) {
        if (c == '\\') {
            c = '/';
        }
    }
    if (s.empty() || s[0] != '/') {
        s = '/' + s;
    }
    return "file://" + s;
}

std::string uri_to_path(const std::string &uri) {
    std::string s = uri;
    if (starts_with(s, "file://")) {
        s = s.substr(7);
    }
    // Percent-decode %XX sequences
    std::string decoded;
    decoded.reserve(s.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(s[i]);
    }
#ifdef _WIN32
    // Convert /C:/foo/bar -> C:/foo/bar on Windows
    if (decoded.size() >= 3 && decoded[0] == '/' && std::isalpha(static_cast<unsigned char>(decoded[1])) && decoded[2] == ':') {
        decoded.erase(0, 1);
    }
#endif
    return decoded;
}
