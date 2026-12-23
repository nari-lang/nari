// Interp-block pre-resolution
#include "ast.h"
#include "parser/lexer.h"
#include "parser_api.h"
#include "parser_internal.h"
#include "token.h"

#include <string>
#include <utility>
#include <vector>

using nari::FunctionPtr;

namespace Parser {

// pre-parse expression fragments in StringInterpolationExpr nodes so the
// runtime and bytecode compiler don't need to re-invoke the parser.

void ri_stmt(nari::Stmt *s, std::vector<ParseError> *errors);
void ri_block(nari::BlockStmt *blk, std::vector<ParseError> *errors);

// Shift fragment AST positions back to real file coordinates. The fragment
// was parsed inside a wrapper prefix on line 1; later lines line up as-is.
static void adj_pos(nari::ASTNode &node, int el, int ec, int prefix_len) {
    if (node.line <= 1) {
        node.line = el;
        node.col = ec + (node.col - (prefix_len + 1));
        if (node.col < 1) {
            node.col = 1;
        }
    } else {
        node.line += el - 1;
    }
}

static void adj_expr(nari::Expr *e, int el, int ec, int prefix_len);
static void adj_stmt(nari::Stmt *s, int el, int ec, int prefix_len);
static void adj_block(nari::BlockStmt *blk, int el, int ec, int prefix_len) {
    if (!blk) {
        return;
    }
    for (auto &s : blk->stmts) {
        adj_stmt(s.get(), el, ec, prefix_len);
    }
}

static void adj_expr(nari::Expr *e, int el, int ec, int prefix_len) {
    if (!e) {
        return;
    }
    adj_pos(*e, el, ec, prefix_len);
    if (e->kind == nari::ExprKind::Binary) {
        auto *be = static_cast<nari::BinaryExpr *>(e);
        adj_expr(be->left.get(), el, ec, prefix_len);
        adj_expr(be->right.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Unary) {
        adj_expr(static_cast<nari::UnaryExpr *>(e)->operand.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Call) {
        auto *ce = static_cast<nari::CallExpr *>(e);
        adj_expr(ce->callee.get(), el, ec, prefix_len);
        for (auto &a : ce->args) {
            adj_expr(a.get(), el, ec, prefix_len);
        }
    } else if (e->kind == nari::ExprKind::ArrayLiteral) {
        for (auto &el2 : static_cast<nari::ArrayLiteralExpr *>(e)->elements) {
            adj_expr(el2.get(), el, ec, prefix_len);
        }
    } else if (e->kind == nari::ExprKind::ObjectLiteral) {
        for (auto &kv : static_cast<nari::ObjectLiteralExpr *>(e)->entries) {
            adj_expr(kv.second.get(), el, ec, prefix_len);
        }
    } else if (e->kind == nari::ExprKind::Index) {
        auto *ie = static_cast<nari::IndexExpr *>(e);
        adj_expr(ie->object.get(), el, ec, prefix_len);
        adj_expr(ie->index.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Member) {
        adj_expr(static_cast<nari::MemberExpr *>(e)->object.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::New) {
        for (auto &a : static_cast<nari::NewExpr *>(e)->args) {
            adj_expr(a.get(), el, ec, prefix_len);
        }
    } else if (e->kind == nari::ExprKind::Ternary) {
        auto *te = static_cast<nari::TernaryExpr *>(e);
        adj_expr(te->condition.get(), el, ec, prefix_len);
        adj_expr(te->true_expr.get(), el, ec, prefix_len);
        adj_expr(te->false_expr.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Function) {
        auto *fe = static_cast<nari::FunctionExpr *>(e);
        for (auto &param : fe->params) {
            adj_expr(param.default_value.get(), el, ec, prefix_len);
        }
        adj_block(fe->body.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Spawn) {
        adj_block(static_cast<nari::SpawnExpr *>(e)->body.get(), el, ec, prefix_len);
    } else if (e->kind == nari::ExprKind::Match) {
        auto *me = static_cast<nari::MatchExpr *>(e);
        adj_expr(me->scrutinee.get(), el, ec, prefix_len);
        for (auto &arm : me->arms) {
            adj_expr(arm.body.get(), el, ec, prefix_len);
        }
    } else if (e->kind == nari::ExprKind::StringInterpolation) {
        for (auto &sub : static_cast<nari::StringInterpolationExpr *>(e)->exprs) {
            adj_expr(sub.get(), el, ec, prefix_len);
        }
    }
}

static void adj_stmt(nari::Stmt *s, int el, int ec, int prefix_len) {
    if (!s) {
        return;
    }
    adj_pos(*s, el, ec, prefix_len);
    if (s->stmt_kind == nari::StmtKind::Expr) {
        adj_expr(static_cast<nari::ExprStmt *>(s)->expr.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::VarDecl) {
        adj_expr(static_cast<nari::VarDeclStmt *>(s)->initializerExpr.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::Assign) {
        adj_expr(static_cast<nari::AssignStmt *>(s)->value.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::IndexAssign) {
        auto *ia = static_cast<nari::IndexAssignStmt *>(s);
        adj_expr(ia->target.get(), el, ec, prefix_len);
        adj_expr(ia->value.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::Return) {
        adj_expr(static_cast<nari::ReturnStmt *>(s)->value.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::Block) {
        adj_block(static_cast<nari::BlockStmt *>(s), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::If) {
        auto *is = static_cast<nari::IfStmt *>(s);
        adj_expr(is->cond.get(), el, ec, prefix_len);
        adj_stmt(is->then_branch.get(), el, ec, prefix_len);
        adj_stmt(is->else_branch.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::While) {
        auto *ws = static_cast<nari::WhileStmt *>(s);
        adj_expr(ws->cond.get(), el, ec, prefix_len);
        adj_stmt(ws->body.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::For) {
        auto *fs = static_cast<nari::ForStmt *>(s);
        adj_stmt(fs->init.get(), el, ec, prefix_len);
        adj_expr(fs->cond.get(), el, ec, prefix_len);
        adj_stmt(fs->post.get(), el, ec, prefix_len);
        adj_stmt(fs->body.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::ForEach) {
        auto *fes = static_cast<nari::ForEachStmt *>(s);
        adj_expr(fes->iterable.get(), el, ec, prefix_len);
        adj_stmt(fes->body.get(), el, ec, prefix_len);
    } else if (s->stmt_kind == nari::StmtKind::Switch) {
        auto *ss = static_cast<nari::SwitchStmt *>(s);
        adj_expr(ss->value.get(), el, ec, prefix_len);
        for (auto &c : ss->cases) {
            adj_expr(c.match.get(), el, ec, prefix_len);
            adj_block(c.body.get(), el, ec, prefix_len);
        }
        adj_block(ss->default_body.get(), el, ec, prefix_len);
    }
}

void ri_expr(nari::Expr *e, std::vector<ParseError> *errors) {
    if (!e) {
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::StringInterpolation) {
        auto *sie = static_cast<nari::StringInterpolationExpr *>(e);
        if (sie->exprs.empty() && !sie->expr_sources.empty()) {
            for (size_t ei = 0; ei < sie->expr_sources.size(); ei++) {
                const std::string &src = sie->expr_sources[ei];
                std::string previous_filename = current_filename;
                set_source_filename(sie->filename);
                FuncList funcs;
                // TODO: kinda ugly way of doing interp slots
                // but this doesn't technically break anything, it's never exposed to the user, and it's free speed wise
                std::string prefix = "let __nari_interp_slot__ = (";
                std::string wrapped = prefix + src + ");";
                if (sie->function_scope) {
                    std::string hdr = "func __nari_interp_expression__() { ";
                    prefix = hdr + prefix;
                    wrapped = hdr + wrapped + " }";
                }
                const int prefix_len = static_cast<int>(prefix.size());
                const bool have_pos = ei < sie->expr_positions.size();
                const int err_line0 = have_pos ? sie->expr_positions[ei].first : sie->line;
                const int err_col0 = have_pos ? sie->expr_positions[ei].second : sie->col;
                if (src.find_first_not_of(" \t\r\n") == std::string::npos) {
                    constexpr const std::string_view str_expr_err = "String interpolation expression must contain an expression!";

                    if (errors) {
                        ParseError err;
                        err.filename = sie->filename;
                        err.line = err_line0;
                        err.col = err_col0;
                        err.message = str_expr_err;
                        errors->push_back(std::move(err));
                    } else {
                        Token tok;
                        tok.line = err_line0;
                        tok.col = err_col0;
                        tok.filename = sie->filename;
                        fatal_error(std::string(str_expr_err), &tok);
                    }
                    set_source_filename(previous_filename);
                    sie->exprs.push_back(nullptr);
                    continue;
                }
                auto translate_pos = [&](int &ln, int &col) {
                    if (ln <= 1) {
                        ln = err_line0;
                        col = err_col0 + (col - (prefix_len + 1));
                        if (col < 1) {
                            col = 1;
                        }
                    } else {
                        ln = err_line0 + ln - 1;
                    }
                };
                if (errors) {
                    auto result = parse_program_recovering(wrapped);
                    for (auto &error : result.errors) {
                        translate_pos(error.line, error.col);
                        errors->push_back(std::move(error));
                    }
                    funcs = std::move(result.functions);
                } else {
                    funcs = parse_program_from_source(wrapped);
                }
                set_source_filename(previous_filename);
                nari::ExprPtr parsed;
                nari::Function *fragment = nullptr;
                if (sie->function_scope) {
                    for (auto &fn : funcs) {
                        if (fn && fn->name == "__nari_interp_expression__") {
                            fragment = fn.get();
                            break;
                        }
                    }
                } else if (funcs.size() >= 2) {
                    fragment = funcs[1].get();
                }
                if (fragment && fragment->body && !fragment->body->stmts.empty()) {
                    auto *stmt = fragment->body->stmts[0].get();
                    if (stmt && stmt->stmt_kind == nari::StmtKind::VarDecl) {
                        parsed = std::move(static_cast<nari::VarDeclStmt *>(stmt)->initializerExpr);
                    }
                }
                if (parsed && have_pos) {
                    adj_expr(parsed.get(), err_line0, err_col0, prefix_len);
                }
                sie->exprs.push_back(std::move(parsed));
            }
        }
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Binary) {
        auto *be = static_cast<nari::BinaryExpr *>(e);
        ri_expr(be->left.get(), errors);
        ri_expr(be->right.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Unary) {
        auto *ue = static_cast<nari::UnaryExpr *>(e);
        ri_expr(ue->operand.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Call) {
        auto *ce = static_cast<nari::CallExpr *>(e);
        ri_expr(ce->callee.get(), errors);
        for (auto &a : ce->args) {
            ri_expr(a.get(), errors);
        }
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::ArrayLiteral) {
        auto *ae = static_cast<nari::ArrayLiteralExpr *>(e);
        for (auto &el : ae->elements) {
            ri_expr(el.get(), errors);
        }
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::ObjectLiteral) {
        auto *oe = static_cast<nari::ObjectLiteralExpr *>(e);
        for (auto &kv : oe->entries) {
            ri_expr(kv.second.get(), errors);
        }
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Index) {
        auto *ie = static_cast<nari::IndexExpr *>(e);
        ri_expr(ie->object.get(), errors);
        ri_expr(ie->index.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Member) {
        auto *me = static_cast<nari::MemberExpr *>(e);
        ri_expr(me->object.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::New) {
        auto *ne = static_cast<nari::NewExpr *>(e);
        for (auto &a : ne->args) {
            ri_expr(a.get(), errors);
        }
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Ternary) {
        auto *te = static_cast<nari::TernaryExpr *>(e);
        ri_expr(te->condition.get(), errors);
        ri_expr(te->true_expr.get(), errors);
        ri_expr(te->false_expr.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Function) {
        auto *fe = static_cast<nari::FunctionExpr *>(e);
        for (auto &p : fe->params) {
            ri_expr(p.default_value.get(), errors);
        }
        ri_block(fe->body.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Spawn) {
        auto *se = static_cast<nari::SpawnExpr *>(e);
        ri_block(se->body.get(), errors);
        return;
    }
    if ((e) != nullptr && (e)->kind == nari::ExprKind::Match) {
        auto *me2 = static_cast<nari::MatchExpr *>(e);
        ri_expr(me2->scrutinee.get(), errors);
        for (auto &arm : me2->arms) {
            ri_expr(arm.body.get(), errors);
        }
        return;
    }
}

void ri_stmt(nari::Stmt *s, std::vector<ParseError> *errors) {
    if (!s) {
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::Expr) {
        auto *es = static_cast<nari::ExprStmt *>(s);
        ri_expr(es->expr.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::VarDecl) {
        auto *vd = static_cast<nari::VarDeclStmt *>(s);
        ri_expr(vd->initializerExpr.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::Assign) {
        auto *as = static_cast<nari::AssignStmt *>(s);
        ri_expr(as->value.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::IndexAssign) {
        auto *ia = static_cast<nari::IndexAssignStmt *>(s);
        ri_expr(ia->target.get(), errors);
        ri_expr(ia->value.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::Return) {
        auto *rs = static_cast<nari::ReturnStmt *>(s);
        ri_expr(rs->value.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::Block) {
        auto *blk = static_cast<nari::BlockStmt *>(s);
        ri_block(blk, errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::If) {
        auto *is = static_cast<nari::IfStmt *>(s);
        ri_expr(is->cond.get(), errors);
        ri_stmt(is->then_branch.get(), errors);
        ri_stmt(is->else_branch.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::While) {
        auto *ws = static_cast<nari::WhileStmt *>(s);
        ri_expr(ws->cond.get(), errors);
        ri_stmt(ws->body.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::For) {
        auto *fs = static_cast<nari::ForStmt *>(s);
        ri_stmt(fs->init.get(), errors);
        ri_expr(fs->cond.get(), errors);
        ri_stmt(fs->post.get(), errors);
        ri_stmt(fs->body.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::ForEach) {
        auto *fes = static_cast<nari::ForEachStmt *>(s);
        ri_expr(fes->iterable.get(), errors);
        ri_stmt(fes->body.get(), errors);
        return;
    }
    if ((s) != nullptr && (s)->stmt_kind == nari::StmtKind::Switch) {
        auto *ss = static_cast<nari::SwitchStmt *>(s);
        ri_expr(ss->value.get(), errors);
        for (auto &c : ss->cases) {
            ri_expr(c.match.get(), errors);
            ri_block(c.body.get(), errors);
        }
        ri_block(ss->default_body.get(), errors);
        return;
    }
}

void ri_block(nari::BlockStmt *blk, std::vector<ParseError> *errors) {
    if (!blk) {
        return;
    }
    for (auto &s : blk->stmts) {
        ri_stmt(s.get(), errors);
    }
}

void resolve_interp_exprs(std::vector<FunctionPtr> &funcs, std::vector<ParseError> *errors) {
    for (auto &fn : funcs) {
        if (fn && fn->body) {
            ri_block(fn->body.get(), errors);
        }
    }
}

} // namespace Parser
