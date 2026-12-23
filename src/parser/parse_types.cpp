/*
  parse_types.cpp
  Parser class methods split verbatim from parser.cpp.
*/

#include "parser/parser.h"

namespace Parser {

bool Parser::skip_balanced(size_t &pos, TokenKind open, TokenKind close) const {
    if (pos >= toks.size() || toks[pos].kind != open) {
        return false;
    }
    int depth = 1;
    ++pos;
    while (pos < toks.size() && depth > 0 && toks[pos].kind != TokenKind::TK_EOF) {
        const TokenKind k = toks[pos].kind;
        if (k == open) {
            ++depth;
        } else if (k == close) {
            --depth;
        } else if (close == TokenKind::TK_GT && k == TokenKind::TK_RSHIFT) {
            depth -= 2;
        }
        ++pos;
    }
    return depth <= 0;
}

bool Parser::skip_type_annotation(size_t &pos) const {
    auto skip_postfix = [&](auto &self_primary, size_t &p) -> bool {
        if (!self_primary(self_primary, p)) {
            return false;
        }
        while (p < toks.size()) {
            if (toks[p].kind == TokenKind::TK_LBRACKET) {
                if (p + 1 < toks.size() && toks[p + 1].kind == TokenKind::TK_RBRACKET) {
                    p += 2;
                    continue;
                }
                if (p + 2 < toks.size() && toks[p + 1].kind == TokenKind::TK_NUMBER && toks[p + 2].kind == TokenKind::TK_RBRACKET) {
                    p += 3;
                    continue;
                }
                break;
            }
            if (toks[p].kind == TokenKind::TK_PROPAGATE || toks[p].kind == TokenKind::TK_QUESTION) {
                ++p;
                continue;
            }
            break;
        }
        return true;
    };

    auto skip_primary = [&](auto &self_primary, size_t &p) -> bool {
        if (p >= toks.size() || toks[p].kind == TokenKind::TK_EOF) {
            return false;
        }
        const TokenKind k = toks[p].kind;
        if (k == TokenKind::TK_IDENT) {
            ++p;
            if (p < toks.size() && toks[p].kind == TokenKind::TK_LT && !skip_balanced(p, TokenKind::TK_LT, TokenKind::TK_GT)) {
                return false;
            }
            return true;
        }
        if (k == TokenKind::TK_LPAREN) {
            if (!skip_balanced(p, TokenKind::TK_LPAREN, TokenKind::TK_RPAREN)) {
                return false;
            }
            // Function type: (...) => ReturnType
            if (p < toks.size() && toks[p].kind == TokenKind::TK_FATARROW) {
                ++p;
                return skip_type_annotation(p);
            }
            return true;
        }
        if (k == TokenKind::TK_LBRACKET) {
            return skip_balanced(p, TokenKind::TK_LBRACKET, TokenKind::TK_RBRACKET);
        }
        if (k == TokenKind::TK_LBRACE) {
            return skip_balanced(p, TokenKind::TK_LBRACE, TokenKind::TK_RBRACE);
        }
        return false;
    };

    // Optional leading '|'
    if (pos < toks.size() && toks[pos].kind == TokenKind::TK_PIPE) {
        ++pos;
    }
    if (!skip_postfix(skip_primary, pos)) {
        return false;
    }
    while (pos < toks.size() && toks[pos].kind == TokenKind::TK_PIPE) {
        ++pos;
        if (!skip_postfix(skip_primary, pos)) {
            return false;
        }
    }
    return true;
}

bool Parser::looks_like_func_keyword_decl() {
    // func IDENT ['<' generic params '>'] '(' ... ')' [-> type] '{'
    if (peek().kind != TokenKind::TK_IDENT || peek().text != "func") {
        return false;
    }
    if (peek(1).kind != TokenKind::TK_IDENT) {
        return false;
    }
    size_t lparen = idx + 2;
    if (lparen < toks.size() && toks[lparen].kind == TokenKind::TK_LT && !skip_balanced(lparen, TokenKind::TK_LT, TokenKind::TK_GT)) {
        return false;
    }
    if (lparen >= toks.size() || toks[lparen].kind != TokenKind::TK_LPAREN) {
        return false;
    }
    // find matching RPAREN
    size_t next_idx = lparen;
    skip_balanced(next_idx, TokenKind::TK_LPAREN, TokenKind::TK_RPAREN);
    // after ')' we might have '-> <type_expr>' before '{'
    if (next_idx < toks.size() && toks[next_idx].kind == TokenKind::TK_ARROW) {
        ++next_idx;
        if (!skip_type_annotation(next_idx)) {
            return false;
        }
    }
    if (next_idx < toks.size() && toks[next_idx].kind == TokenKind::TK_LBRACE) {
        return true;
    }
    return false;
}

bool Parser::looks_like_call_type_args() const {
    size_t pos = idx;
    if (pos >= toks.size() || toks[pos].kind != TokenKind::TK_LT) {
        return false;
    }
    ++pos; // skip '<'
    if (pos >= toks.size()) {
        return false;
    }
    while (true) {
        if (!skip_type_annotation(pos)) {
            return false;
        }
        if (pos < toks.size() && toks[pos].kind == TokenKind::TK_COMMA) {
            ++pos;
            continue;
        }
        break;
    }
    if (pos >= toks.size() || toks[pos].kind != TokenKind::TK_GT) {
        return false;
    }
    ++pos; // skip '>'
    return pos < toks.size() && toks[pos].kind == TokenKind::TK_LPAREN;
}

bool Parser::looks_like_foreach_loop() {
    // for ( IDENT in ... )
    // for ( IDENT , IDENT in ... )
    // for ( let IDENT of ... )
    // for ( let IDENT , IDENT of ... )
    if (peek().kind != TokenKind::TK_IDENT || peek().text != "for") {
        return false;
    }
    if (peek(1).kind != TokenKind::TK_LPAREN) {
        return false;
    }

    // determine offset of the first variable name token
    bool has_let = (peek(2).kind == TokenKind::TK_IDENT && peek(2).text == "let");
    size_t v = has_let ? 3 : 2; // idx of first variable name

    if (peek(v).kind != TokenKind::TK_IDENT) {
        return false;
    }

    // single-var: for ( [let] IDENT in|of ... )
    if (peek(v + 1).kind == TokenKind::TK_IDENT && (peek(v + 1).text == "in" || peek(v + 1).text == "of")) {
        return true;
    }
    // two-var: for ( [let] IDENT , IDENT in|of ... )
    if (peek(v + 1).kind == TokenKind::TK_COMMA && peek(v + 2).kind == TokenKind::TK_IDENT && peek(v + 3).kind == TokenKind::TK_IDENT &&
        (peek(v + 3).text == "in" || peek(v + 3).text == "of")) {
        return true;
    }
    return false;
}

bool Parser::looks_like_type_decl() {
    // type IDENT { or type IDENT< (generics) or type IDENT = TypeExpr or type IDENT BaseType
    if (peek().kind != TokenKind::TK_IDENT || peek().text != "type") {
        return false;
    }
    if (peek(1).kind != TokenKind::TK_IDENT) {
        return false;
    }
    if (peek(2).kind == TokenKind::TK_LBRACE || peek(2).kind == TokenKind::TK_LT || peek(2).kind == TokenKind::TK_IDENT ||
        peek(2).kind == TokenKind::TK_EQUAL) {
        return true;
    }
    return false;
}

bool Parser::looks_like_union_decl() {
    return peek().kind == TokenKind::TK_IDENT && peek().text == "union" && peek(1).kind == TokenKind::TK_IDENT && peek(2).kind == TokenKind::TK_LBRACE;
}

bool Parser::looks_like_enum_decl() {
    // enum IDENT { or enum IDENT< (generics)
    if (peek().kind != TokenKind::TK_IDENT || peek().text != "enum") {
        return false;
    }
    if (peek(1).kind != TokenKind::TK_IDENT) {
        return false;
    }
    if (peek(2).kind == TokenKind::TK_LBRACE || peek(2).kind == TokenKind::TK_LT) {
        return true;
    }
    return false;
}

bool Parser::looks_like_class_decl() {
    // class IDENT { or class IDENT< (generics) or class IDENT extends
    if (peek().kind != TokenKind::TK_IDENT || peek().text != "class") {
        return false;
    }
    if (peek(1).kind != TokenKind::TK_IDENT) {
        return false;
    }
    if (peek(2).kind == TokenKind::TK_LBRACE || peek(2).kind == TokenKind::TK_LT || (peek(2).kind == TokenKind::TK_IDENT && peek(2).text == "extends")) {
        return true;
    }
    return false;
}

nari::TypeDeclPtr Parser::parse_type_decl() {
    if (recover_failed_) {
        return nullptr;
    }
    const bool is_union = peek().text == "union";
    next(); // consume 'type' or 'union'
    const Token &nameTok = next();
    if (nameTok.kind != TokenKind::TK_IDENT) {
        error_and_exit(is_union ? "Expected union name after 'union'" : "Expected type name after 'type'");
        return {};
    }
    auto type_decl = std::make_unique<nari::TypeDecl>(nameTok.text, is_union ? nari::TypeDeclKind::Union : nari::TypeDeclKind::Struct);
    set_loc(type_decl.get(), nameTok);

    if (!is_union) {
        parse_generic_arguments(type_decl.get());
        if (recover_failed_) {
            return {};
        }
    }

    // Check if this is a type alias or a struct definition
    if (peek().kind == TokenKind::TK_LBRACE) {
        if (!expect(TokenKind::TK_LBRACE, "type body start '{'")) {
            return {};
        }

        while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
            // Parse field: name?: type or name: type[]
            if (peek().kind != TokenKind::TK_IDENT) {
                error_and_exit("Expected field name in type declaration");
                return {};
            }
            std::string field_name = next().text;
            bool is_optional = false;
            if (peek().kind == TokenKind::TK_QUESTION || peek().kind == TokenKind::TK_PROPAGATE) {
                next();
                is_optional = true;
            }

            if (!expect(TokenKind::TK_COLON, "':' after field name")) {
                return {};
            }

            auto field_type = parse_type_annotation();
            if (recover_failed_) {
                return {};
            }
            type_decl->fields.emplace_back(field_name, std::move(field_type), is_optional);

            if (peek().kind == TokenKind::TK_SEMICOLON || peek().kind == TokenKind::TK_COMMA) {
                next();
            }
        }

        if (!expect(TokenKind::TK_RBRACE, "type body end '}'")) {
            return {};
        }
    } else if (!is_union && (peek().kind == TokenKind::TK_EQUAL || peek().kind == TokenKind::TK_IDENT)) {
        // type alias: type NewName = TypeExpr  OR  type NewName ExistingType
        if (peek().kind == TokenKind::TK_EQUAL) {
            next(); // consume '='
        }
        type_decl->alias_target = parse_type_annotation();
        if (recover_failed_) {
            return {};
        }

        if (peek().kind == TokenKind::TK_SEMICOLON) {
            next();
        }
    } else {
        error_and_exit("Expected '{' for type definition or '=' / type expression for alias");
        return {};
    }

    return type_decl;
}

bool Parser::consume_type_gt() {
    if (pending_gt_ > 0) {
        --pending_gt_;
        return true;
    }
    if (peek().kind == TokenKind::TK_GT) {
        next();
        return true;
    }
    if (peek().kind == TokenKind::TK_RSHIFT) {
        next();
        pending_gt_ += 1; // consumed one '>', one '>' left pending
        return true;
    }
    return false;
}

bool Parser::looks_like_function_type() const {
    size_t p = idx;
    return skip_balanced(p, TokenKind::TK_LPAREN, TokenKind::TK_RPAREN) && p < toks.size() && toks[p].kind == TokenKind::TK_FATARROW;
}

// TypeScript-like type expression parser:
//   type_expr    := '|'? postfix_type ('|' postfix_type)*
//   postfix_type := primary_type ('[]' | '[' NUMBER ']' | '?')*
//   primary_type := '(' func_params ')' '=>' type_expr
//                 | '(' type_expr ')'
//                 | '[' (type_expr (',' type_expr)* ','?)? ']'
//                 | '{' (IDENT '?'? ':' type_expr (',' | ';')?)* '}'
//                 | IDENT ('<' type_expr (',' type_expr)* '>')?
std::unique_ptr<nari::TypeAnnotation> Parser::parse_type_annotation() {
    if (recover_failed_) {
        return nullptr;
    }
    // Optional leading '|'
    if (peek().kind == TokenKind::TK_PIPE) {
        next();
    }
    auto first = parse_postfix_type();
    if (recover_failed_ || !first) {
        return nullptr;
    }
    if (peek().kind != TokenKind::TK_PIPE) {
        return first;
    }
    std::vector<nari::TypeAnnotationPtr> members;
    members.push_back(std::move(first));
    while (peek().kind == TokenKind::TK_PIPE) {
        next(); // consume '|'
        auto rhs = parse_postfix_type();
        if (recover_failed_ || !rhs) {
            return nullptr;
        }
        members.push_back(std::move(rhs));
    }
    return nari::TypeAnnotation::make_union(std::move(members));
}

std::unique_ptr<nari::TypeAnnotation> Parser::parse_postfix_type() {
    auto base = parse_primary_type();
    if (recover_failed_ || !base) {
        return nullptr;
    }
    while (!is_eof() && pending_gt_ == 0) {
        if (peek().kind == TokenKind::TK_LBRACKET) {
            next(); // consume '['
            if (peek().kind == TokenKind::TK_RBRACKET) {
                next(); // consume ']'
                base = nari::TypeAnnotation::make_array(std::move(base));
            } else {
                if (peek().kind != TokenKind::TK_NUMBER) {
                    error_and_exit("Expected a positive integer fixed array size");
                    return {};
                }
                const std::string count_text = next().text;
                if (count_text.empty() || count_text.find_first_not_of("0123456789") != std::string::npos) {
                    error_and_exit("Fixed array size must be a positive integer literal");
                    return {};
                }
                char *end = nullptr;
                unsigned long long count = std::strtoull(count_text.c_str(), &end, 10);
                if (!end || *end != '\0' || count == 0 || count > nari::MAX_FIXED_ARRAY_COUNT) {
                    error_and_exit("Fixed array size is out of range");
                    return {};
                }
                if (!expect(TokenKind::TK_RBRACKET, "']' after fixed array size")) {
                    return {};
                }
                if (base->kind != nari::TypeKind::Named || base->is_array || base->fixed_array_count > 0) {
                    error_and_exit("Fixed array size is only supported on named element types");
                    return {};
                }
                base->fixed_array_count = static_cast<size_t>(count);
            }
        } else if (peek().kind == TokenKind::TK_PROPAGATE || peek().kind == TokenKind::TK_QUESTION) {
            next(); // consume '?'
            base = nari::TypeAnnotation::make_optional(std::move(base));
        } else {
            break;
        }
    }
    return base;
}

std::unique_ptr<nari::TypeAnnotation> Parser::parse_primary_type() {
    if (recover_failed_) {
        return nullptr;
    }

    // Function type (...) => Ret  OR  Parenthesized type (T)
    if (peek().kind == TokenKind::TK_LPAREN) {
        if (looks_like_function_type()) {
            next(); // consume '('
            auto fn_type = std::make_unique<nari::TypeAnnotation>();
            fn_type->kind = nari::TypeKind::Function;
            while (!is_eof() && peek().kind != TokenKind::TK_RPAREN) {
                bool is_rest = false;
                if (peek().kind == TokenKind::TK_ELLIPSIS) {
                    next();
                    is_rest = true;
                }
                std::string pname;
                bool is_opt = false;
                // Check for named param: IDENT ':' Type  OR  IDENT '?' ':' Type
                if (peek().kind == TokenKind::TK_IDENT &&
                    (peek(1).kind == TokenKind::TK_COLON ||
                     ((peek(1).kind == TokenKind::TK_PROPAGATE || peek(1).kind == TokenKind::TK_QUESTION) && peek(2).kind == TokenKind::TK_COLON))) {
                    pname = next().text;
                    if (peek().kind == TokenKind::TK_PROPAGATE || peek().kind == TokenKind::TK_QUESTION) {
                        next();
                        is_opt = true;
                    }
                    next(); // consume ':'
                }
                auto ptype = parse_type_annotation();
                if (recover_failed_ || !ptype) {
                    return nullptr;
                }
                fn_type->func_params.emplace_back(std::move(pname), std::move(ptype), is_opt, is_rest);
                if (peek().kind == TokenKind::TK_COMMA) {
                    next();
                } else if (peek().kind != TokenKind::TK_RPAREN) {
                    error_and_exit("Expected ',' or ')' in function type parameter list");
                    return nullptr;
                }
            }
            if (!expect(TokenKind::TK_RPAREN, "')' after function type parameters")) {
                return nullptr;
            }
            if (!expect(TokenKind::TK_FATARROW, "'=>' in function type")) {
                return nullptr;
            }
            fn_type->return_type = parse_type_annotation();
            if (recover_failed_ || !fn_type->return_type) {
                return nullptr;
            }
            return fn_type;
        }
        // Parenthesized type: (T)
        next(); // consume '('
        auto inner = parse_type_annotation();
        if (recover_failed_ || !inner) {
            return nullptr;
        }
        if (!expect(TokenKind::TK_RPAREN, "')' after parenthesized type")) {
            return nullptr;
        }
        return inner;
    }

    // Tuple type: [T1, T2, ...]
    if (peek().kind == TokenKind::TK_LBRACKET) {
        next(); // consume '['
        auto tup = std::make_unique<nari::TypeAnnotation>();
        tup->kind = nari::TypeKind::Tuple;
        while (!is_eof() && peek().kind != TokenKind::TK_RBRACKET) {
            auto elem = parse_type_annotation();
            if (recover_failed_ || !elem) {
                return nullptr;
            }
            tup->tuple_types.push_back(std::move(elem));
            if (peek().kind == TokenKind::TK_COMMA) {
                next();
            } else if (peek().kind != TokenKind::TK_RBRACKET) {
                error_and_exit("Expected ',' or ']' in tuple type");
                return nullptr;
            }
        }
        if (!expect(TokenKind::TK_RBRACKET, "']' after tuple type")) {
            return nullptr;
        }
        return tup;
    }

    // Structural object type: { x: int, y?: string }
    if (peek().kind == TokenKind::TK_LBRACE) {
        next(); // consume '{'
        auto obj = std::make_unique<nari::TypeAnnotation>();
        obj->kind = nari::TypeKind::Object;
        while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
            if (peek().kind != TokenKind::TK_IDENT && peek().kind != TokenKind::TK_STRING) {
                error_and_exit("Expected field name in object type");
                return nullptr;
            }
            std::string fname = next().text;
            bool is_opt = false;
            if (peek().kind == TokenKind::TK_PROPAGATE || peek().kind == TokenKind::TK_QUESTION) {
                next();
                is_opt = true;
            }
            if (!expect(TokenKind::TK_COLON, "':' after object type field name")) {
                return nullptr;
            }
            auto ftype = parse_type_annotation();
            if (recover_failed_ || !ftype) {
                return nullptr;
            }
            obj->object_fields.emplace_back(std::move(fname), std::move(ftype), is_opt);
            if (peek().kind == TokenKind::TK_COMMA || peek().kind == TokenKind::TK_SEMICOLON) {
                next();
            }
        }
        if (!expect(TokenKind::TK_RBRACE, "'}' after object type")) {
            return nullptr;
        }
        return obj;
    }

    // Named type: IDENT ('<' type_expr (',' type_expr)* '>')?
    if (peek().kind != TokenKind::TK_IDENT) {
        error_and_exit("Expected type name");
        return {};
    }
    std::string type_name = next().text;
    auto type_ann = std::make_unique<nari::TypeAnnotation>(type_name);

    if (pending_gt_ == 0 && peek().kind == TokenKind::TK_LT) {
        next(); // consume '<'
        while (!is_eof()) {
            if (pending_gt_ > 0 || peek().kind == TokenKind::TK_GT || peek().kind == TokenKind::TK_RSHIFT) {
                break;
            }
            auto arg = parse_type_annotation();
            if (recover_failed_ || !arg) {
                return nullptr;
            }
            type_ann->generic_params.push_back(arg->to_string());
            type_ann->generic_args.push_back(std::move(arg));
            if (pending_gt_ == 0 && peek().kind == TokenKind::TK_COMMA) {
                next();
            } else {
                break;
            }
        }
        if (!consume_type_gt()) {
            error_and_exit("Expected '>' after generic type arguments");
            return nullptr;
        }
    }

    return type_ann;
}

nari::EnumDeclPtr Parser::parse_enum_decl() {
    if (recover_failed_) {
        return nullptr;
    }
    next(); // consume 'enum'
    const Token &nameTok = next();
    if (nameTok.kind != TokenKind::TK_IDENT) {
        error_and_exit("Expected enum name after 'enum'");
        return {};
    }
    auto enum_decl = std::make_unique<nari::EnumDecl>(nameTok.text);
    set_loc(enum_decl.get(), nameTok);

    // parse generic parameters
    parse_generic_arguments(enum_decl.get());
    if (recover_failed_) {
        return {};
    }

    if (!expect(TokenKind::TK_LBRACE, "enum body start '{'")) {
        return {};
    }

    while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
        // Parse variant: Name or Name(T) or Name { field: T }
        if (peek().kind != TokenKind::TK_IDENT) {
            error_and_exit("Expected variant name in enum declaration");
            return {};
        }
        std::string variant_name = next().text;
        nari::EnumVariant variant(variant_name);

        // Check for tuple variant: Some(T)
        if (peek().kind == TokenKind::TK_LPAREN) {
            next(); // consume '('
            while (!is_eof() && peek().kind != TokenKind::TK_RPAREN) {
                auto field_type = parse_type_annotation();
                if (recover_failed_) {
                    return {};
                }
                variant.tuple_fields.push_back(std::move(field_type));

                if (peek().kind == TokenKind::TK_COMMA) {
                    next(); // consume ','
                } else if (peek().kind != TokenKind::TK_RPAREN) {
                    error_and_exit("Expected ',' or ')' in variant fields");
                    return {};
                }
            }
            if (!expect(TokenKind::TK_RPAREN, "')' after variant fields")) {
                return {};
            }
        }

        else if (peek().kind == TokenKind::TK_LBRACE) {
            next(); // consume '{'
            while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
                if (peek().kind != TokenKind::TK_IDENT) {
                    error_and_exit("Expected field name in variant");
                    return {};
                }
                std::string field_name = next().text;
                if (!expect(TokenKind::TK_COLON, "':' after field name")) {
                    return {};
                }

                auto field_type = parse_type_annotation();
                if (recover_failed_) {
                    return {};
                }
                variant.named_fields.emplace_back(field_name, std::move(field_type));

                if (peek().kind == TokenKind::TK_COMMA) {
                    next(); // consume ','
                } else if (peek().kind != TokenKind::TK_RBRACE) {
                    error_and_exit("Expected ',' or '}' in variant fields");
                    return {};
                }
            }
            if (!expect(TokenKind::TK_RBRACE, "'}' after variant fields")) {
                return {};
            }
        }

        enum_decl->variants.push_back(std::move(variant));

        // optional comma
        if (peek().kind == TokenKind::TK_COMMA) {
            next();
        }
    }

    if (!expect(TokenKind::TK_RBRACE, "enum body end '}'")) {
        return {};
    }
    return enum_decl;
}

nari::ClassDeclPtr Parser::parse_class_decl() {
    if (recover_failed_) {
        return nullptr;
    }
    next(); // consume 'class'
    const Token &nameTok = next();
    if (nameTok.kind != TokenKind::TK_IDENT) {
        error_and_exit("Expected class name after 'class'");
        return {};
    }
    auto class_decl = std::make_unique<nari::ClassDecl>(nameTok.text);
    set_loc(class_decl.get(), nameTok);
    class_decl->origin_module = current_origin_module;

    // parse generic parameters
    parse_generic_arguments(class_decl.get());
    if (recover_failed_) {
        return {};
    }

    // Parse optional extends clause
    if (peek().kind == TokenKind::TK_IDENT && peek().text == "extends") {
        next(); // consume 'extends'
        const Token &parentTok = peek();
        if (parentTok.kind != TokenKind::TK_IDENT) {
            error_and_exit("Expected parent class name after 'extends'");
            return {};
        }
        class_decl->parent_name = next().text;
    }

    if (!expect(TokenKind::TK_LBRACE, "class body start '{'")) {
        return {};
    }

    // parse class body: fields and methods with visibility modifiers
    while (!is_eof() && peek().kind != TokenKind::TK_RBRACE) {
        // parse visibility: public or private (default to public)
        nari::Visibility visibility = nari::Visibility::Public;

        if (peek().kind == TokenKind::TK_IDENT) {
            if (peek().text == "public") {
                next(); // consume 'public'
                visibility = nari::Visibility::Public;
            } else if (peek().text == "private") {
                next(); // consume 'private'
                visibility = nari::Visibility::Private;
            }
        }

        // parse optional 'static' modifier
        bool is_static = false;
        if (peek().kind == TokenKind::TK_IDENT && peek().text == "static") {
            next(); // consume 'static'
            is_static = true;
        }

        // constructor ('init') or method: identifier followed by '('
        if (peek().kind == TokenKind::TK_IDENT && peek(1).kind == TokenKind::TK_LPAREN) {
            FunctionScopeGuard function_scope(function_depth);
            const Token &methodTok = next();
            const bool is_ctor = (methodTok.text == "init");
            nari::ClassMethod method(methodTok.text, visibility);
            set_loc(&method, methodTok);
            method.origin_module = current_origin_module;
            method.is_constructor = is_ctor;

            const char *open_msg = is_ctor ? "'(' for constructor parameters" : "'(' for method parameters";
            const char *close_msg = is_ctor ? "')' after constructor parameters" : "')' after method parameters";
            if (!parse_parameter_list(method.params, open_msg, close_msg)) {
                return {};
            }

            // parse optional return type (methods only)
            if (!is_ctor && peek().kind == TokenKind::TK_ARROW) {
                next(); // consume '->'
                method.return_type = parse_type_annotation();
                if (recover_failed_) {
                    return {};
                }
            }

            method.body = parse_block();
            if (recover_failed_) {
                return {};
            }

            method.is_static = is_static;
            class_decl->methods.push_back(std::move(method));
            continue;
        }

        // otherwise it's a field: name: type or name: type = default
        if (peek().kind != TokenKind::TK_IDENT) {
            error_and_exit("Expected field or method name in class body");
            return {};
        }
        const Token &fieldTok = next();
        std::string field_name = fieldTok.text;

        nari::TypeAnnotationPtr field_type = nullptr;
        if (peek().kind == TokenKind::TK_COLON) {
            next();
            field_type = parse_type_annotation();
            if (recover_failed_) {
                return {};
            }
        } else if (peek().kind != TokenKind::TK_EQUAL && peek().kind != TokenKind::TK_SEMICOLON) {
            error_and_exit("Expected ':' after field name");
            return {};
        }

        // Parse optional default value
        ExprPtr default_value = nullptr;
        if (peek().kind == TokenKind::TK_EQUAL) {
            next(); // consume '='
            default_value = parse_expression();
            if (recover_failed_) {
                return {};
            }
        }

        class_decl->fields.emplace_back(field_name, visibility, std::move(field_type), std::move(default_value));
        set_loc(&class_decl->fields.back(), fieldTok);
        class_decl->fields.back().is_static = is_static;

        if (peek().kind == TokenKind::TK_SEMICOLON) {
            next();
        }
    }

    if (!expect(TokenKind::TK_RBRACE, "class body end '}'")) {
        return {};
    }
    return class_decl;
}

} // namespace Parser
