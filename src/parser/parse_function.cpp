/*
  parse_function.cpp
  Parser class methods split verbatim from parser.cpp.
*/

#include "parser/parser.h"

namespace Parser {

bool Parser::parse_parameter_list(std::vector<nari::Param> &out, const char *open_msg, const char *close_msg) {
    if (!expect(TokenKind::TK_LPAREN, open_msg)) {
        return false;
    }
    bool seen_rest = false;
    if (peek().kind != TokenKind::TK_RPAREN) {
        while (true) {
            bool is_rest = false;
            if (peek().kind == TokenKind::TK_ELLIPSIS) {
                if (seen_rest) {
                    error_and_exit("Only one rest parameter is allowed");
                    return false;
                }
                seen_rest = true;
                is_rest = true;
                next();
            }
            if (peek().kind != TokenKind::TK_IDENT) {
                error_and_exit("Expected parameter name");
                return false;
            }
            std::string pname = next().text;
            bool is_optional = false;
            if (!is_rest && (peek().kind == TokenKind::TK_PROPAGATE || peek().kind == TokenKind::TK_QUESTION)) {
                next();
                is_optional = true;
            }
            nari::TypeAnnotationPtr param_type = nullptr;
            if (peek().kind == TokenKind::TK_COLON) {
                next();
                param_type = parse_type_annotation();
                if (recover_failed_) {
                    return false;
                }
            }
            ExprPtr default_value = nullptr;
            if (!is_rest && peek().kind == TokenKind::TK_EQUAL) {
                next();
                default_value = parse_expression();
                if (recover_failed_) {
                    return false;
                }
            } else if (is_rest && peek().kind == TokenKind::TK_EQUAL) {
                error_and_exit("Rest parameter cannot have a default value");
                return false;
            }
            out.emplace_back(pname, std::move(default_value), is_rest, std::move(param_type), is_optional);
            if (is_rest) {
                if (peek().kind == TokenKind::TK_COMMA) {
                    error_and_exit("Rest parameter must be last");
                    return false;
                }
                break;
            }
            if (peek().kind == TokenKind::TK_COMMA) {
                next();
            } else {
                break;
            }
        }
    }
    return expect(TokenKind::TK_RPAREN, close_msg);
}

FunctionPtr Parser::parse_function() {
    if (recover_failed_) {
        return nullptr;
    }
    // consume 'func'
    next();
    FunctionScopeGuard function_scope(function_depth);
    const Token &nameTok = next();
    if (nameTok.kind != TokenKind::TK_IDENT) {
        error_and_exit("Expected function name after 'func'");
        return {};
    }
    auto fn = std::make_unique<nari::Function>();
    fn->name = nameTok.text;
    fn->line = nameTok.line;
    fn->col = nameTok.col;
    fn->filename = nameTok.filename.empty() ? current_filename : nameTok.filename;
    fn->origin_module = current_origin_module;
    parse_generic_arguments(fn.get());
    if (recover_failed_) {
        return {};
    }
    if (!parse_parameter_list(fn->params, "function params start '('", "function params end ')'")) {
        return {};
    }

    // parse optional return type: -> type or -> type[]
    if (peek().kind == TokenKind::TK_ARROW) {
        next(); // consume '->'
        fn->return_type = parse_type_annotation();
        if (recover_failed_) {
            return {};
        }
    }

    fn->body = parse_block();
    if (recover_failed_) {
        return {};
    }
    return fn;
}

BlockPtr Parser::parse_block() {
    if (recover_failed_) {
        return nullptr;
    }
    if (!expect(TokenKind::TK_LBRACE, "block start '{'")) {
        return {};
    }
    auto blk = std::make_unique<nari::BlockStmt>();
    while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
        if (peek().kind == TokenKind::TK_SEMICOLON) {
            next();
            continue;
        }
        auto stmt = parse_stmt();
        if (recover_failed_) {
            return {};
        }
        if (stmt) {
            blk->stmts.push_back(std::move(stmt));
        } else {
            break;
        }
    }
    if (!expect(TokenKind::TK_RBRACE, "block end '}'")) {
        return {};
    }
    prune_dead_code(blk.get());
    optimize_block(blk.get());
    propagate_consts(blk.get());
    return blk;
}

void Parser::prune_dead_code(nari::BlockStmt *blk) {
    if (!blk) {
        return;
    }
    bool seen_return = false;
    for (size_t i = 0; i < blk->stmts.size(); ++i) {
        if (seen_return) {
            blk->stmts.erase(blk->stmts.begin() + i, blk->stmts.end());
            break;
        }
        if ((blk->stmts[i].get()) != nullptr && (blk->stmts[i].get())->stmt_kind == nari::StmtKind::Return) {
            seen_return = true;
        }
    }
}

void Parser::optimize_block(nari::BlockStmt *blk) {
    if (!blk) {
        return;
    }

    for (size_t i = 0; i < blk->stmts.size(); ++i) {
        auto *fs =
            ((blk->stmts[i].get()) != nullptr && (blk->stmts[i].get())->stmt_kind == nari::StmtKind::For ? static_cast<nari::ForStmt *>(blk->stmts[i].get())
                                                                                                         : nullptr);
        if (!fs) {
            continue;
        }
        nari::Stmt *prev = (i > 0) ? blk->stmts[i - 1].get() : nullptr;
        auto replacement = try_optimize_for(fs, prev);
        if (replacement) {
            if (replacement->stmt_kind == nari::StmtKind::Block) {
                // Splice block replacements into this block so declarations
                // they contain keep this block's scope (not a nested one).
                auto *rblk = static_cast<nari::BlockStmt *>(replacement.get());
                std::vector<nari::StmtPtr> spliced;
                spliced.reserve(rblk->stmts.size());
                for (auto &s : rblk->stmts) {
                    spliced.push_back(std::move(s));
                }
                const size_t count = spliced.size();
                blk->stmts.erase(blk->stmts.begin() + static_cast<std::ptrdiff_t>(i));
                blk->stmts.insert(
                    blk->stmts.begin() + static_cast<std::ptrdiff_t>(i), std::make_move_iterator(spliced.begin()), std::make_move_iterator(spliced.end())
                );
                if (count > 0) {
                    i += count - 1;
                }
            } else {
                blk->stmts[i] = std::move(replacement);
            }
        }
    }
}

} // namespace Parser
