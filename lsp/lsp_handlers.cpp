/*
  lsp_handlers.cpp
  NariLspServer request handlers
*/

#include "common_data.h"
#include "lsp_server.h"

#include <functional>
#include <set>
#include <sstream>
#include <tuple>

// Semantic token type indices must match the legend emitted by handle_initialize.
static constexpr int ST_NAMESPACE = 0;
static constexpr int ST_TYPE = 1;
static constexpr int ST_CLASS = 2;
static constexpr int ST_ENUM = 3;
static constexpr int ST_PARAM = 7;
static constexpr int ST_VARIABLE = 8;
static constexpr int ST_FUNCTION = 12;
// Token modifier bits.
static constexpr int SM_DECLARATION = (1 << 0);

static const char *NariKeywords[] = { "let",   "global", "func",     "return", "if",      "else", "while", "for",   "foreach",
                                      "in",    "break",  "continue", "class",  "new",     "this", "type",  "enum",  "match",
                                      "spawn", "import", "export",   "public", "private", "null", "true",  "false", nullptr };

static const struct {
    const char *name;
    const char *detail;
} NariBuiltins[] = { { "print", "func print(...)" },
                     { "panic", "func panic(value) -> never" },
                     { "to_string", "func to_string(value) -> string" },
                     { "to_number", "func to_number(value) -> number" },
                     { "to_bool", "func to_bool(value) -> bool" },
                     { "typeof", "func typeof(value) -> string" },
                     { "is_number", "func is_number(value) -> bool" },
                     { "is_string", "func is_string(value) -> bool" },
                     { "is_bool", "func is_bool(value) -> bool" },
                     { "is_array", "func is_array(value) -> bool" },
                     { "is_object", "func is_object(value) -> bool" },
                     { "is_function", "func is_function(value) -> bool" },
                     { "parse_int", "func parse_int(str, radix?) -> number" },
                     { "parse_float", "func parse_float(str) -> number" },
                     { "random", "func random() -> number" },
                     { "time", "func time() -> number" },
                     { "range", "func range(start, end, step?) -> number[]" },
                     { "set_timeout", "func set_timeout(fn, delay)" },
                     { "set_interval", "func set_interval(fn, interval) -> number" },
                     { "clear_interval", "func clear_interval(id)" },
                     { "read_line", "func read_line() -> string" },
                     { nullptr, nullptr } };

static json make_pos(int line, int col) {
    json p;
    p["line"] = int64_t(line);
    p["character"] = int64_t(col);
    return p;
}

static json make_range(int start_line, int start_col, int end_line, int end_col) {
    json r;
    r["start"] = make_pos(start_line, start_col);
    r["end"] = make_pos(end_line, end_col);
    return r;
}

static json make_location(const std::string &uri, int line, int col, int len) {
    json loc;
    loc["uri"] = uri;
    loc["range"] = make_range(line, col, line, col + len);
    return loc;
}

static json make_text_edit(int start_line, int start_col, int end_line, int end_col, const std::string &new_text) {
    json edit;
    edit["range"] = make_range(start_line, start_col, end_line, end_col);
    edit["newText"] = new_text;
    return edit;
}

static json make_completion_item(const std::string &label, const std::string &detail, int kind) {
    json item;
    item["label"] = label;
    item["detail"] = detail;
    item["kind"] = kind;
    return item;
}

static json make_completion_item(const std::string &label, int kind) {
    json item;
    item["label"] = label;
    item["kind"] = kind;
    return item;
}

static std::string extract_doc_uri(const json &params) {
    return params.contains("textDocument") ? params["textDocument"].value("uri", std::string{}) : std::string{};
}

static void extract_doc_pos(const json &params, std::string &uri, int &line, int &col) {
    uri = extract_doc_uri(params);
    const auto &pos = params.contains("position") ? params["position"] : json{};
    line = pos.value("line", 0);
    col = pos.value("character", 0);
}

static std::string trim_ws(std::string_view s) {
    size_t b = s.find_first_not_of(" \t\r");
    if (b == std::string_view::npos) {
        return {};
    }
    size_t e = s.find_last_not_of(" \t\r");
    return std::string(s.substr(b, e - b + 1));
}

static std::string resolve_import_path_safe(const std::string &spec, const std::string &uri) {
#ifndef DISABLE_PARSER
    return Parser::resolve_import_path(spec, uri_to_path(uri));
#else
    (void)spec;
    (void)uri;
    return {};
#endif
}

static void strip_type_suffix(std::string &base_type) {
    size_t generic = base_type.find('<');
    if (generic != std::string::npos) {
        base_type.resize(generic);
    }
    if (base_type.size() >= 2 && base_type.compare(base_type.size() - 2, 2, "[]") == 0) {
        base_type.resize(base_type.size() - 2);
    }
}

void NariLspServer::handle_initialize(const json &id) {
    json result;
    result["capabilities"]["textDocumentSync"] = 1;
    result["capabilities"]["completionProvider"]["triggerCharacters"] = json::array({ "." });
    result["capabilities"]["completionProvider"]["resolveProvider"] = false;
    result["capabilities"]["hoverProvider"] = true;
    result["capabilities"]["signatureHelpProvider"]["triggerCharacters"] = json::array({ "(", "," });
    result["capabilities"]["definitionProvider"] = true;
    result["capabilities"]["referencesProvider"] = true;
    result["capabilities"]["typeDefinitionProvider"] = true;
    // Code actions: quickfix (unused vars) + refactor (wrap in try/catch)
    result["capabilities"]["codeActionProvider"]["codeActionKinds"] = json::array({ "quickfix", "refactor" });
    result["capabilities"]["codeActionProvider"]["resolveProvider"] = false;
    // Inlay hints (variable type annotations)
    result["capabilities"]["inlayHintProvider"] = true;
    // Semantic tokens (full document)
    {
        json legend;
        legend["tokenTypes"] = json::array({ "namespace", "type",     "class",      "enum",   "interface", "struct",  "typeParameter", "parameter",
                                             "variable",  "property", "enumMember", "event",  "function",  "method",  "macro",         "keyword",
                                             "modifier",  "comment",  "string",     "number", "regexp",    "operator" });
        legend["tokenModifiers"] = json::array({ "declaration", "definition", "readonly", "static", "deprecated", "abstract", "async", "modification",
                                                 "documentation", "defaultLibrary" });
        result["capabilities"]["semanticTokensProvider"]["legend"] = std::move(legend);
        result["capabilities"]["semanticTokensProvider"]["full"] = true;
    }
    result["serverInfo"]["name"] = "nari-lsp";
    result["serverInfo"]["version"] = "0.1.0";
    send_response(id, std::move(result));
}

void NariLspServer::handle_shutdown(const json &id) {
    send_response(id, nullptr);
}

void NariLspServer::handle_did_open(const json &params) {
    const auto &_td0 = params.contains("textDocument") ? params["textDocument"] : json{};
    std::string uri = _td0.value("uri", std::string{});
    std::string content = _td0.value("text", std::string{});
    if (uri.empty()) {
        return;
    }

    const std::size_t h = std::hash<std::string>{}(content);
    {
        std::unique_lock<std::shared_timed_mutex> lock(docs_mutex);
        DocState &doc = docs[uri];
        doc.content = content;
        doc.content_hash = h;
        doc.parsed_hash = 0;
        doc.symbols.clear();
        doc.classes.clear();
        doc.object_literals.clear();
    }
    enqueue_parse(uri, content, h);
}

void NariLspServer::handle_did_change(const json &params) {
    std::string uri = extract_doc_uri(params);
    if (uri.empty()) {
        return;
    }
    if (!params.contains("contentChanges") || !params["contentChanges"].is_array() || params["contentChanges"].empty()) {
        return;
    }
    std::string content = params["contentChanges"].back().value("text", std::string{});
    // Skip the expensive re-parse if content is identical to what we already have.
    std::size_t h = std::hash<std::string>{}(content);
    {
        std::unique_lock<std::shared_timed_mutex> lock(docs_mutex);
        DocState &doc = docs[uri];
        if (doc.content_hash == h) {
            lsp_log("didChange: unchanged " + uri);
            return;
        }
        doc.content = content;
        doc.content_hash = h;
    }
    enqueue_parse(uri, content, h);
}

void NariLspServer::handle_did_close(const json &params) {
    std::string uri = extract_doc_uri(params);
    if (uri.empty()) {
        return;
    }
    {
        std::unique_lock<std::shared_timed_mutex> lock(docs_mutex);
        docs.erase(uri);
    }
    json p;
    p["uri"] = uri;
    p["diagnostics"] = json::array();
    send_notification("textDocument/publishDiagnostics", std::move(p));
}

void NariLspServer::handle_completion(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);
    // Hold a shared lock while reading docs (parse thread may be committing).
    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);

    lsp_log(
        "completion request: uri=" + uri + " line=" + std::to_string(line) + " col=" + std::to_string(col) + " doc_known=" + (docs.count(uri) ? "yes" : "no") +
        " symbols=" + (docs.count(uri) ? std::to_string(docs[uri].symbols.size()) : "n/a")
    );

    // Determine prefix at cursor position
    std::string prefix;
    int word_start_col = col;
    if (docs.count(uri)) {
        auto wp = word_at(docs[uri].content, line, col);
        prefix = wp.first;
        word_start_col = wp.second;
    }

    lsp_log("completion prefix: '" + prefix + "'");

    // Import edit: insert after any top imports, with a blank line before
    // the first line of code when one is not already there.
    auto make_import_edit = [&](const std::string &ename, const std::string &spec) {
        std::string text = "import { " + ename + " } from \"" + spec + "\";\n";
        int insert_line = 0;
        if (docs.count(uri)) {
            auto doc_lines = lsp_split_lines(docs[uri].content);
            while (insert_line < static_cast<int>(doc_lines.size()) && starts_with(trim_ws(doc_lines[insert_line]), "import ")) {
                insert_line++;
            }
            bool blank_after = insert_line >= static_cast<int>(doc_lines.size()) || trim_ws(doc_lines[insert_line]).empty();
            if (!blank_after) {
                text += "\n";
            }
        }
        return make_text_edit(insert_line, 0, insert_line, 0, text);
    };

    // Function items insert a snippet with one tabstop per parameter name
    // from the signature detail, ending after the closing paren.
    auto add_call_parens = [&](json &list) {
        auto param_names_of = [](const std::string &detail) {
            std::vector<std::string> names;
            size_t open = detail.find('(');
            if (open == std::string::npos) {
                return names;
            }
            int depth = 0;
            size_t close = std::string::npos;
            for (size_t i = open; i < detail.size(); i++) {
                if (detail[i] == '(' || detail[i] == '<' || detail[i] == '[') {
                    depth++;
                } else if (detail[i] == ')' || detail[i] == '>' || detail[i] == ']') {
                    if (--depth == 0) {
                        close = i;
                        break;
                    }
                }
            }
            if (close == std::string::npos) {
                return names;
            }
            std::string inner = detail.substr(open + 1, close - open - 1);
            int inner_depth = 0;
            size_t part_start = 0;
            auto push_part = [&](size_t part_end) {
                std::string part = inner.substr(part_start, part_end - part_start);
                size_t b = part.find_first_not_of(" \t");
                size_t e = part.find_last_not_of(" \t\r");
                if (b == std::string::npos) {
                    return;
                }
                part = part.substr(b, e - b + 1);
                if (starts_with(part, "...")) {
                    part = part.substr(3);
                }
                size_t name_end = part.find_first_of(":=");
                std::string name = (name_end == std::string::npos) ? part : part.substr(0, name_end);
                size_t ne = name.find_last_not_of(" \t\r");
                if (ne != std::string::npos) {
                    names.push_back(name.substr(0, ne + 1));
                }
            };
            for (size_t i = 0; i <= inner.size(); i++) {
                if (i == inner.size() || (inner[i] == ',' && inner_depth == 0)) {
                    push_part(i);
                    part_start = i + 1;
                } else if (inner[i] == '(' || inner[i] == '<' || inner[i] == '[') {
                    inner_depth++;
                } else if (inner[i] == ')' || inner[i] == '>' || inner[i] == ']') {
                    inner_depth--;
                }
            }
            return names;
        };

        for (size_t idx = 0; idx < list.size(); idx++) {
            auto &item = list[idx];
            if (item.contains("textEdit")) {
                continue;
            }
            bool is_func = item.value("kind", 0) == CK_Function || starts_with(item.value("detail", std::string()), "func ");
            if (!is_func) {
                continue;
            }
            std::string snippet = item.value("label", std::string()) + "(";
            auto params = param_names_of(item.value("detail", std::string()));
            for (size_t pi = 0; pi < params.size(); pi++) {
                if (pi) {
                    snippet += ", ";
                }
                snippet += "${" + std::to_string(pi + 1) + ":" + params[pi] + "}";
            }
            snippet += ")$0";
            item["textEdit"] = make_text_edit(line, word_start_col, line, col, snippet);
            item["insertTextFormat"] = 2;
        }
    };

    json items = json::array();
    auto send_items = [&]() {
        json result;
        result["isIncomplete"] = false;
        add_call_parens(items);
        result["items"] = std::move(items);
        send_response(id, std::move(result));
    };

    // dot-completion: detect "receiver.prefix"
    // get the source line so we can inspect the character before the word.
    std::string src_line;
    if (docs.count(uri)) {
        std::istringstream _ss(docs[uri].content);
        std::string _ln;
        int _cur = 0;
        while (std::getline(_ss, _ln)) {
            if (_cur == line) {
                src_line = _ln;
                break;
            }
            _cur++;
        }
    }
    std::string receiver;
    {
        int dot_pos = word_start_col - 1;
        if (dot_pos >= 0 && dot_pos < static_cast<int>(src_line.size()) && src_line[dot_pos] == '.') {
            int re = dot_pos;
            int rs = re;
            while (rs > 0 && (std::isalnum(static_cast<unsigned char>(src_line[rs - 1])) || src_line[rs - 1] == '_')) {
                rs--;
            }
            if (rs < re) {
                receiver = src_line.substr(rs, re - rs);
            }
        }
    }
    // Full receiver expression before the dot (may be a call: `f().x`).
    bool has_dot = false;
    std::string expr_receiver;
    {
        int dot_pos = word_start_col - 1;
        if (dot_pos >= 0 && dot_pos < static_cast<int>(src_line.size()) && src_line[dot_pos] == '.') {
            has_dot = true;
            int paren = 0, brack = 0, brace = 0;
            int i = dot_pos - 1;
            while (i >= 0) {
                char c = src_line[i];
                if (c == '"' || c == '\'' || c == '`') {
                    char quote = c;
                    i--;
                    while (i >= 0 && src_line[i] != quote) {
                        if (src_line[i] == '\\') {
                            i--;
                        }
                        i--;
                    }
                    i--;
                    continue;
                }
                if (c == ')') {
                    paren++;
                } else if (c == '(') {
                    if (!paren) {
                        break;
                    }
                    paren--;
                } else if (c == ']') {
                    brack++;
                } else if (c == '[') {
                    if (!brack) {
                        break;
                    }
                    brack--;
                } else if (c == '}') {
                    brace++;
                } else if (c == '{') {
                    if (!brace) {
                        break;
                    }
                    brace--;
                } else if (!paren && !brack && !brace) {
                    if (c == ' ' || c == '\t') {
                        int j = i;
                        while (j >= 0 && (src_line[j] == ' ' || src_line[j] == '\t')) {
                            j--;
                        }
                        if (j >= 0 &&
                            (std::isalnum(static_cast<unsigned char>(src_line[j])) || src_line[j] == '_' || src_line[j] == ')' || src_line[j] == ']')) {
                            i = j;
                            continue;
                        }
                        break;
                    }
                    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.')) {
                        break;
                    }
                }
                i--;
            }
            std::string raw = src_line.substr(i + 1, dot_pos - (i + 1));
            expr_receiver = trim_ws(raw);
        }
    }

    if (has_dot) {
        if (docs.count(uri)) {
            std::string doc_fs_path = uri_to_path(uri);
            const int cursor_line_1 = line + 1;
            if (const ObjectLiteralInfo *info = find_object_literal_info(docs[uri].object_literals, docs[uri].symbols, receiver, doc_fs_path, cursor_line_1)) {
                for (const auto &mem : info->members) {
                    if (starts_with(mem.name, prefix)) {
                        items.push_back(make_completion_item(mem.name, mem.detail, mem.kind));
                    }
                }
                send_items();
                return;
            }

            // Module namespace ("import fs from ..."):
            // members are the symbols declared in that module's file.
            {
                std::string module_source;
                for (const auto &sym : docs[uri].symbols) {
                    if (sym.name == receiver && sym.kind == CK_Module) {
                        module_source = sym.source_file;
                        break;
                    }
                }
                if (!module_source.empty()) {
                    for (const auto &sym : docs[uri].symbols) {
                        if (sym.source_file == module_source && sym.kind != CK_Variable && sym.name != receiver && starts_with(sym.name, prefix)) {
                            items.push_back(make_completion_item(sym.name, sym.detail, sym.kind));
                        }
                    }
                    send_items();
                    return;
                }
            }

            // Unimported std object:
            // offer its members with an auto-import edit.
            if (builtins_ready_.load(std::memory_order_acquire)) {
                StdExportInfo info;
                bool found = false;
                {
                    std::lock_guard<std::mutex> lock(builtins_mutex_);
                    auto iit = std_export_index_.find(receiver);
                    if (iit != std_export_index_.end() && !iit->second.object_members.empty()) {
                        info = iit->second;
                        found = true;
                    }
                }
                if (found) {
                    for (const auto &[mname, mdetail] : info.object_members) {
                        if (!starts_with(mname, prefix)) {
                            continue;
                        }
                        json item = make_completion_item(mname, mdetail, starts_with(mdetail, "func ") ? static_cast<int>(CK_Method) : static_cast<int>(CK_Field));
                        item["additionalTextEdits"] = json::array({ make_import_edit(receiver, info.module_spec) });
                        items.push_back(std::move(item));
                    }
                    send_items();
                    return;
                }
            }

            auto add_class_members = [&](const ClassInfo &ci, bool static_only) {
                for (const auto &member : ci.members) {
                    if (member.is_static != static_only || !starts_with(member.name, prefix)) {
                        continue;
                    }
                    items.push_back(make_completion_item(member.name, member.detail, member.is_method ? static_cast<int>(CK_Method) : static_cast<int>(CK_Field)));
                }
            };

            std::string receiver_class = resolve_receiver_class_name({ docs[uri].symbols, docs[uri].classes, doc_fs_path, cursor_line_1 }, receiver);
            if (!receiver_class.empty()) {
                bool static_only = (receiver == receiver_class);
                for (const auto &ci : docs[uri].classes) {
                    if (ci.name != receiver_class) {
                        continue;
                    }
                    add_class_members(ci, static_only);
                    send_items();
                    return;
                }
            }
        }

        // Complex receiver:
        // resolve its type and offer that type's members.
        if (!expr_receiver.empty() && docs.count(uri)) {
            const std::string doc_path_c = uri_to_path(uri);
            const int cursor_line_c = line + 1;
            auto return_type_of = [](const std::string &detail) {
                size_t arrow = detail.rfind(" -> ");
                return (arrow == std::string::npos) ? std::string() : trim_ws(detail.substr(arrow + 4));
            };
            std::function<std::string(const std::string &)> resolve_callee_return = [&](const std::string &callee) -> std::string {
                for (const char *kw : { "return ", "let ", "const ", "global " }) {
                    if (starts_with(callee, kw)) {
                        return resolve_callee_return(callee.substr(std::string(kw).size()));
                    }
                }
                if (starts_with(callee, "new ")) {
                    return callee.substr(4);
                }
                size_t dot = callee.rfind('.');
                if (dot != std::string::npos) {
                    std::string obj = callee.substr(0, dot);
                    std::string member = callee.substr(dot + 1);
                    bool obj_simple =
                        !obj.empty() && obj.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string::npos;
                    if (obj_simple) {
                        if (const ObjectLiteralInfo *info =
                                find_object_literal_info(docs[uri].object_literals, docs[uri].symbols, obj, doc_path_c, cursor_line_c)) {
                            for (const auto &mem : info->members) {
                                if (mem.name == member) {
                                    return return_type_of(mem.detail);
                                }
                            }
                        }
                        for (const auto &sym : docs[uri].symbols) {
                            if (sym.name == obj && sym.kind == CK_Module) {
                                for (const auto &mem : docs[uri].symbols) {
                                    if (mem.source_file == sym.source_file && mem.name == member) {
                                        return return_type_of(mem.detail);
                                    }
                                }
                            }
                        }
                        // Class instance method call: c.m().x
                        std::string recv_class = resolve_receiver_class_name({ docs[uri].symbols, docs[uri].classes, doc_path_c, cursor_line_c }, obj);
                        if (!recv_class.empty()) {
                            if (const MemberInfo *mi = find_class_member(docs[uri].classes, recv_class, member)) {
                                if (!mi->return_type.empty()) {
                                    return mi->return_type;
                                }
                                return return_type_of(mi->detail);
                            }
                        }
                    }
                    return std::string();
                }
                if (const SymInfo *sym = find_symbol_in_scope(docs[uri].symbols, callee, doc_path_c, cursor_line_c)) {
                    if (!sym->call_return_type.empty()) {
                        return sym->call_return_type;
                    }
                    return return_type_of(sym->detail);
                }
                if (builtins_ready_.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> lock(builtins_mutex_);
                    auto it = builtin_syms_.find(callee);
                    if (it != builtin_syms_.end()) {
                        return return_type_of(it->second.detail);
                    }
                }
                // Direct variant ctor call: Err(9).x -> Result members.
                return variant_ctor_enum_name(callee);
            };
            std::function<std::string(std::string)> resolve_expr_return = [&](std::string expr) {
                if (expr.size() >= 6 && expr.compare(expr.size() - 6, 6, ".await") == 0) {
                    std::string awaited = resolve_expr_return(expr.substr(0, expr.size() - 6));
                    if (awaited.size() > 8 && starts_with(awaited, "Handle<") && awaited.back() == '>') {
                        return awaited.substr(7, awaited.size() - 8);
                    }
                    return awaited;
                }
                if (!expr.empty() && expr.back() == ')') {
                    int depth = 0;
                    for (int i = static_cast<int>(expr.size()) - 1; i >= 0; i--) {
                        if (expr[i] == ')') {
                            depth++;
                        } else if (expr[i] == '(') {
                            if (--depth == 0) {
                                std::string callee = expr.substr(0, static_cast<size_t>(i));
                                size_t b = callee.find_first_not_of(" \t");
                                size_t e = callee.find_last_not_of(" \t\r");
                                return resolve_callee_return(b == std::string::npos ? std::string() : callee.substr(b, e - b + 1));
                            }
                        }
                    }
                    return std::string();
                }
                if (const SymInfo *sym = find_symbol_in_scope(docs[uri].symbols, expr, doc_path_c, cursor_line_c)) {
                    if (!sym->inferred_type.empty()) {
                        return sym->inferred_type;
                    }
                    // let r = some.call(...), resolve the assigned call.
                    for (const auto &dl : lsp_split_lines(docs[uri].content)) {
                        std::string t = dl;
                        size_t tb = t.find_first_not_of(" \t");
                        if (tb != std::string::npos) {
                            t = t.substr(tb);
                        }
                        for (const char *kw : { "let ", "const ", "global ", "" }) {
                            std::string head = std::string(kw) + expr;
                            if (!starts_with(t, head)) {
                                continue;
                            }
                            size_t p = head.size();
                            while (p < t.size() && (t[p] == ' ' || t[p] == '\t')) {
                                p++;
                            }
                            if (p >= t.size() || t[p] != '=' || (p + 1 < t.size() && t[p + 1] == '=')) {
                                continue;
                            }
                            std::string rhs = t.substr(p + 1);
                            size_t rb = rhs.find_first_not_of(" \t");
                            if (rb == std::string::npos) {
                                continue;
                            }
                            rhs = rhs.substr(rb);
                            size_t open = rhs.find('(');
                            if (open != std::string::npos) {
                                return resolve_callee_return(rhs.substr(0, open));
                            }
                        }
                    }
                }
                return std::string();
            };

            std::string rtype = resolve_expr_return(expr_receiver);
            auto add_special_type_methods = [&](const char *const *methods, bool is_property) {
                for (const char *const *mp = methods; *mp; ++mp) {
                    if (!starts_with(*mp, prefix)) {
                        continue;
                    }
                    std::string mdetail = type_member_detail(rtype, *mp);
                    if (mdetail.empty()) {
                        continue;
                    }
                    int kind = is_property ? static_cast<int>(CK_Property)
                                           : (starts_with(mdetail, "func ") ? static_cast<int>(CK_Method) : static_cast<int>(CK_Field));
                    items.push_back(make_completion_item(*mp, mdetail, kind));
                }
                send_items();
            };
            static const char *const kResultMethods[] = { "is_ok", "is_err", "expect", "unwrap", "unwrap_or", "unwrap_err", "map", "map_err", "and_then", "or_else", nullptr };
            static const char *const kOptionMethods[] = { "is_some", "is_none", "expect", "unwrap", "unwrap_or", "map", "and_then", "or_else", "filter", nullptr };
            static const char *const kHandleMethods[] = { "await", "ready", "failed", "error", "status_code", "duration", nullptr };
            if (starts_with(rtype, "Result")) {
                add_special_type_methods(kResultMethods, false);
                return;
            }
            if (starts_with(rtype, "Option")) {
                add_special_type_methods(kOptionMethods, false);
                return;
            }
            if (starts_with(rtype, "Handle")) {
                add_special_type_methods(kHandleMethods, true);
                return;
            }
            {
                std::string base_type = rtype;
                strip_type_suffix(base_type);
                bool served_class = false;
                if (!base_type.empty()) {
                    for (const auto &ci : docs[uri].classes) {
                        if (ci.name != base_type) {
                            continue;
                        }
                        for (const auto &member : ci.members) {
                            if (!member.is_static && starts_with(member.name, prefix)) {
                                items.push_back(make_completion_item(member.name, member.detail, member.is_method ? static_cast<int>(CK_Method) : static_cast<int>(CK_Field)));
                            }
                        }
                        served_class = true;
                    }
                }
                if (served_class) {
                    send_items();
                    return;
                }
            }
        }

        if (!builtins_ready_.load(std::memory_order_acquire)) {
            send_items();
            return;
        }

        std::lock_guard<std::mutex> lock(builtins_mutex_);
        auto it = stdlib_member_syms_.find(receiver);
        if (it != stdlib_member_syms_.end()) {
            for (const auto &mem : it->second) {
                if (starts_with(mem.name, prefix)) {
                    items.push_back(make_completion_item(mem.name, mem.detail, mem.kind));
                }
            }
        } else {
            // Try to resolve the receiver to a typed local variable so we
            // can offer type-specific methods instead of every dot-method.
            std::string resolved_type;
            if (docs.count(uri)) {
                for (const auto &sym : docs[uri].symbols) {
                    if (sym.name == receiver && !sym.inferred_type.empty()) {
                        resolved_type = sym.inferred_type;
                        break;
                    }
                }
            }

            // If we have a known type, serve only that type's methods from the type-specific map.
            auto add_methods = [&](const std::map<std::string, SymInfo> &map) {
                for (const auto &[mname, msym] : map) {
                    if (starts_with(mname, prefix)) {
                        items.push_back(make_completion_item(mname, msym.detail, static_cast<int>(CK_Method)));
                    }
                }
            };
            bool served_from_type = false;
            if (!resolved_type.empty()) {
                auto tit = method_type_syms_.find(normalize_method_receiver_type(resolved_type));
                if (tit != method_type_syms_.end()) {
                    served_from_type = true;
                    add_methods(tit->second);
                }
            }
            if (!served_from_type) {
                add_methods(method_syms_);
            }
        }
        send_items();
        return;
    }

    auto prefix_matches = [&](const std::string &name) {
        return prefix.empty() || starts_with(name, prefix);
    };

    // Keywords
    for (int i = 0; NariKeywords[i]; ++i) {
        std::string kw = NariKeywords[i];
        if (prefix_matches(kw)) {
            items.push_back(make_completion_item(kw, static_cast<int>(CK_Keyword)));
        }
    }

    // built-ins: prefer parsed declarations; fall back to static table
    if (builtins_ready_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(builtins_mutex_);
        for (const auto &[name, sym] : builtin_syms_) {
            if (prefix_matches(name)) {
                items.push_back(make_completion_item(name, sym.detail, sym.kind));
            }
        }
    } else {
        for (int i = 0; NariBuiltins[i].name; ++i) {
            std::string name = NariBuiltins[i].name;
            if (prefix_matches(name)) {
                items.push_back(make_completion_item(name, NariBuiltins[i].detail, static_cast<int>(CK_Function)));
            }
        }
    }

    // Document symbols
    if (docs.count(uri)) {
        for (const auto &sym : docs[uri].symbols) {
            if (prefix_matches(sym.name)) {
                items.push_back(make_completion_item(sym.name, sym.detail, sym.kind));
            }
        }
        for (const auto &ci : docs[uri].classes) {
            if (prefix_matches(ci.name)) {
                items.push_back(make_completion_item(ci.name, int64_t(CK_Class)));
            }
        }
    }

    // Std exports not yet imported: offer with an auto-import edit.
    if (builtins_ready_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(builtins_mutex_);
        for (const auto &[ename, info] : std_export_index_) {
            if (!prefix_matches(ename)) {
                continue;
            }
            bool skip = false;
            if (docs.count(uri)) {
                for (const auto &sym : docs[uri].symbols) {
                    if (sym.name == ename && sym.scope_fn_line == 0) {
                        skip = true;
                        break;
                    }
                }
            }
            for (const auto &item : items) {
                if (item.value("label", std::string()) == ename) {
                    skip = true;
                    break;
                }
            }
            if (skip) {
                continue;
            }
            json item = make_completion_item(ename, info.detail, info.kind);
            item["additionalTextEdits"] = json::array({ make_import_edit(ename, info.module_spec) });
            items.push_back(std::move(item));
        }
    }

    send_items();
}

void NariLspServer::handle_hover(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);
    // Hold a shared lock while reading docs (parse thread may be committing).
    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);

    if (!docs.count(uri)) {
        send_response(id, nullptr);
        return;
    }

    // Check if cursor is on a string literal in an import statement
    {
        int str_start = 0, str_end = 0;
        std::string spec = import_string_at(docs[uri].content, line, col, str_start, str_end);
        if (!spec.empty()) {
            std::string resolved = resolve_import_path_safe(spec, uri);
            std::string hover_text = resolved.empty() ? "Cannot resolve \"" + spec + "\"" : resolved;
            if (starts_with(resolved, "<std>/")) {
                hover_text = "Bundled standard library module: std/" + resolved.substr(6);
            }

            json contents;
            contents["kind"] = "markdown";
            contents["value"] = "`" + hover_text + "`";
            json result;
            result["contents"] = std::move(contents);
            result["range"] = make_range(line, str_start, line, str_end + 1);
            send_response(id, std::move(result));
            return;
        }
    }

    auto wp = word_at(docs[uri].content, line, col);
    const std::string &word = wp.first;
    int word_start = wp.second;
    if (word.empty()) {
        send_response(id, nullptr);
        return;
    }

    std::string detail;
    std::string comment;

    // search in document symbols, keep a pointer so we can pull doc_comment
    const SymInfo *found_sym = nullptr;
    const std::string doc_fs_path_h = uri_to_path(uri);
    const int cursor_line_1h = line + 1;

    // Dot-access receiver: check for "receiver.word" pattern (e.g. Math.pow)
    {
        std::string receiver = receiver_at(docs[uri].content, line, word_start);
        if (!receiver.empty()) {
            std::string module_source;
            for (const auto &sym : docs[uri].symbols) {
                if (sym.name == receiver && sym.kind == CK_Module) {
                    module_source = sym.source_file;
                    break;
                }
            }
            if (!module_source.empty()) {
                for (const auto &sym : docs[uri].symbols) {
                    if (sym.name == word && sym.source_file == module_source && sym.kind != CK_Variable) {
                        found_sym = &sym;
                        break;
                    }
                }
            }
            if (!found_sym) {
                if (const ObjectLiteralInfo *object =
                        find_object_literal_info(docs[uri].object_literals, docs[uri].symbols, receiver, doc_fs_path_h, cursor_line_1h)) {
                    for (const auto &member : object->members) {
                        if (member.name == word) {
                            found_sym = &member;
                            break;
                        }
                    }
                }
            }
            if (!found_sym) {
                std::string receiver_class = resolve_receiver_class_name({ docs[uri].symbols, docs[uri].classes, doc_fs_path_h, cursor_line_1h }, receiver);
                if (!receiver_class.empty()) {
                    bool static_only = (receiver == receiver_class);
                    if (const MemberInfo *member = find_class_member(docs[uri].classes, receiver_class, word, static_only)) {
                        detail = member->detail;
                        comment = member->doc_comment;
                    }
                }
            }
            // unknown receiver (local var, array, string), check stdlib object members then dot-methods
            if (!found_sym && detail.empty() && builtins_ready_.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(builtins_mutex_);
                auto sit = stdlib_member_syms_.find(receiver);
                if (sit != stdlib_member_syms_.end()) {
                    for (const auto &mem : sit->second) {
                        if (mem.name == word) {
                            detail = mem.detail;
                            comment = mem.doc_comment;
                            break;
                        }
                    }
                }
                if (detail.empty()) {
                    auto mit = method_syms_.find(word);
                    if (mit != method_syms_.end()) {
                        detail = mit->second.detail;
                        comment = mit->second.doc_comment;
                    }
                }
            }
            if (!found_sym && detail.empty()) {
                if (const SymInfo *rsym = find_symbol_in_scope(docs[uri].symbols, receiver, doc_fs_path_h, cursor_line_1h)) {
                    detail = type_member_detail(rsym->inferred_type, word);
                }
            }
        }
    }

    // direct search in document symbols, scope-aware for locals/params
    if (!found_sym && detail.empty()) {
        found_sym = find_symbol_in_scope(docs[uri].symbols, word, doc_fs_path_h, cursor_line_1h);
    }
    if (found_sym) {
        detail = found_sym->detail;
        comment = found_sym->doc_comment;
        // If no pre-stored comment, scan backward in the document text
        if (comment.empty() && found_sym->line > 0 && found_sym->source_file == doc_fs_path_h) {
            comment = extract_doc_comment(docs[uri].content, found_sym->line);
        }
    }

    // Search in class names / members
    if (detail.empty()) {
        for (const auto &ci : docs[uri].classes) {
            if (ci.name == word) {
                detail = "class " + ci.name;
                break;
            }
            for (const auto &m : ci.members) {
                if (m.name == word) {
                    detail = m.detail;
                    break;
                }
            }
            if (!detail.empty()) {
                break;
            }
        }
    }

    // Search built-ins (parsed declarations take precedence over the static table)
    if (detail.empty()) {
        if (builtins_ready_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(builtins_mutex_);
            auto it = builtin_syms_.find(word);
            if (it != builtin_syms_.end()) {
                detail = it->second.detail;
                comment = it->second.doc_comment;
            }
        }
        if (detail.empty()) {
            for (int i = 0; NariBuiltins[i].name; ++i) {
                if (word == NariBuiltins[i].name) {
                    detail = NariBuiltins[i].detail;
                    break;
                }
            }
        }
    }

    if (detail.empty()) {
        send_response(id, nullptr);
        return;
    }

    // Markdown: doc comment (if any) above the code block
    std::string hover_md;
    if (!comment.empty()) {
        hover_md = comment + "\n\n";
    }
    hover_md += "```nari\n" + detail + "\n```";

    json contents;
    contents["kind"] = "markdown";
    contents["value"] = std::move(hover_md);

    json result;
    result["contents"] = std::move(contents);
    result["range"] = make_range(line, word_start, line, word_start + static_cast<int>(word.size()));
    send_response(id, std::move(result));
}

void NariLspServer::handle_signature_help(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);
    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    auto doc_it = docs.find(uri);
    if (doc_it == docs.end()) {
        send_response(id, nullptr);
        return;
    }

    const DocState &doc = doc_it->second;
    std::vector<std::string> lines = lsp_split_lines(doc.content);
    if (line < 0 || line >= static_cast<int>(lines.size())) {
        send_response(id, nullptr);
        return;
    }
    std::string before = lines[line].substr(0, std::min<int>(col, lines[line].size()));
    int depth = 0;
    int open = -1;
    for (int i = static_cast<int>(before.size() - 1); i >= 0; --i) {
        if (before[i] == ')') {
            ++depth;
        } else if (before[i] == '(') {
            if (depth == 0) {
                open = i;
                break;
            }
            --depth;
        }
    }
    if (open < 0) {
        send_response(id, nullptr);
        return;
    }

    int end = open;
    int start = end;
    while (start > 0 && (std::isalnum(static_cast<unsigned char>(before[start - 1])) || before[start - 1] == '_' || before[start - 1] == '.')) {
        --start;
    }
    std::string callee = before.substr(start, end - start);
    std::string receiver;
    std::string name = callee;
    size_t dot = callee.rfind('.');
    if (dot != std::string::npos) {
        receiver = callee.substr(0, dot);
        name = callee.substr(dot + 1);
    }

    std::string filename = uri_to_path(uri);
    std::string detail;
    std::string documentation;
    if (receiver.empty()) {
        if (const SymInfo *sym = find_symbol_in_scope(doc.symbols, name, filename, line + 1)) {
            detail = sym->detail;
            documentation = sym->doc_comment;
        }
    } else {
        std::string receiver_type = resolve_receiver_class_name({ doc.symbols, doc.classes, filename, line + 1 }, receiver);
        if (const MemberInfo *member = find_class_member(doc.classes, receiver_type, name)) {
            detail = member->detail;
            documentation = member->doc_comment;
        }
    }
    if (detail.empty()) {
        send_response(id, nullptr);
        return;
    }

    int active_parameter = 0;
    depth = 0;
    for (int i = open + 1; i < static_cast<int>(before.size()); ++i) {
        if (before[i] == '(' || before[i] == '[' || before[i] == '{') {
            ++depth;
        } else if (before[i] == ')' || before[i] == ']' || before[i] == '}') {
            --depth;
        } else if (before[i] == ',' && depth == 0) {
            ++active_parameter;
        }
    }

    json signature;
    signature["label"] = detail;
    if (!documentation.empty()) {
        signature["documentation"] = documentation;
    }
    json result;
    result["signatures"] = json::array({ std::move(signature) });
    result["activeSignature"] = 0;
    result["activeParameter"] = active_parameter;
    send_response(id, std::move(result));
}

void NariLspServer::handle_definition(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);
    // Hold a shared lock while reading docs_ (parse thread may be committing).
    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);

    if (!docs.count(uri)) {
        send_response(id, nullptr);
        return;
    }

    // Ctrl+click on a string literal in an import -> open the file directly
    {
        int str_start = 0, str_end = 0;
        std::string spec = import_string_at(docs[uri].content, line, col, str_start, str_end);
        if (!spec.empty()) {
            std::string resolved = resolve_import_path_safe(spec, uri);
            if (resolved.empty()) {
                send_response(id, nullptr);
                return;
            }
            const std::string target_uri = path_to_uri(std::filesystem::path(resolved));
            if (target_uri.empty()) {
                send_response(id, nullptr);
                return;
            }
            send_response(id, make_location(target_uri, 0, 0, 0));
            return;
        }
    }

    ResolvedSymbol resolved;
    if (!resolve_symbol_at(uri, line, col, resolved)) {
        send_response(id, nullptr);
        return;
    }

    // Convert 1-based parser positions to 0-based LSP positions
    int lsp_line = std::max(0, resolved.sym.line - 1);
    int lsp_col = std::max(0, resolved.sym.col - 1);

    std::string word = word_at(docs[uri].content, line, col).first;
    if (word.empty()) {
        word = resolved.sym.name;
    }

    send_response(id, make_location(resolved.def_uri, lsp_line, lsp_col, static_cast<int>(word.size())));
}

void NariLspServer::handle_references(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);
    const auto &ctx = params.contains("context") ? params["context"] : json{};
    const bool include_decl = ctx.value("includeDeclaration", true);

    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    if (!docs.count(uri)) {
        send_response(id, json::array());
        return;
    }

    ResolvedSymbol target;
    if (!resolve_symbol_at(uri, line, col, target)) {
        send_response(id, json::array());
        return;
    }

    json locations = json::array();
    std::set<std::tuple<std::string, int, int>> seen;

    for (const auto &entry : docs) {
        const std::string &doc_uri = entry.first;
        const auto &doc = entry.second;
        for_each_identifier_occurrence(doc.content, [&](int occ_line, int occ_col, std::string_view ident) {
            if (ident != target.sym.name) {
                return;
            }

            ResolvedSymbol candidate;
            if (!resolve_symbol_at(doc_uri, occ_line, occ_col, candidate)) {
                return;
            }
            if (!same_symbol_identity(candidate.sym, target.sym)) {
                return;
            }

            if (!include_decl && candidate.def_uri == doc_uri && occ_line == std::max(0, candidate.sym.line - 1) &&
                occ_col == std::max(0, candidate.sym.col - 1)) {
                return;
            }

            if (!seen.insert({ doc_uri, occ_line, occ_col }).second) {
                return;
            }

            locations.push_back(make_location(doc_uri, occ_line, occ_col, static_cast<int>(ident.size())));
        });
    }

    send_response(id, std::move(locations));
}

void NariLspServer::handle_code_action(const json &id, const json &params) {
    const auto &context = params.contains("context") ? params["context"] : json{};
    std::string uri = extract_doc_uri(params);

    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    if (!docs.count(uri)) {
        send_response(id, json::array());
        return;
    }
    const std::string content = docs[uri].content; // copy for use below the lock (lock released at scope end)

    json actions = json::array();

    // quick-fix: remove unused variable
    if (context.contains("diagnostics") && context["diagnostics"].is_array()) {
        std::vector<std::string> lines = lsp_split_lines(content);
        for (const auto &diag : context["diagnostics"]) {
            const std::string msg = diag.value("message", std::string{});
            const std::string pfx = "' is declared but never used";
            const size_t quote1 = msg.find('\'');
            const size_t quote2 = msg.find('\'', quote1 + 1);
            if (quote1 == std::string::npos || quote2 == std::string::npos) {
                continue;
            }
            if (msg.find(pfx) == std::string::npos) {
                continue;
            }
            const std::string var_name = msg.substr(quote1 + 1, quote2 - quote1 - 1);
            if (var_name.empty()) {
                continue;
            }

            const auto &d_rng = diag.contains("range") ? diag["range"] : json{};
            const auto &d_start = d_rng.contains("start") ? d_rng["start"] : json{};
            const int diag_line = d_start.value("line", -1);
            const int diag_col = d_start.value("character", 0);
            if (diag_line < 0 || diag_line >= static_cast<int>(lines.size())) {
                continue;
            }

            const std::string &src_line = lines[diag_line];
            std::string trimmed = trim_ws(src_line);

            // Is this a standalone let/global declaration (safe to delete the whole line)?
            const bool is_let_line = starts_with(trimmed, "let ") || starts_with(trimmed, "global ");
            const bool has_no_comma = trimmed.find(',') == std::string::npos;
            const bool is_standalone = is_let_line && has_no_comma;

            auto make_quickfix = [&](const std::string &title, json edit, bool preferred) {
                json changes;
                changes[uri] = json::array({ std::move(edit) });
                json action;
                action["title"] = title;
                action["kind"] = "quickfix";
                action["diagnostics"] = json::array({ diag });
                action["edit"]["changes"] = std::move(changes);
                if (preferred) {
                    action["isPreferred"] = true;
                }
                actions.push_back(std::move(action));
            };

            if (is_standalone) {
                // Delete the whole line (range from {line,0} to {line+1,0})
                const int next_line = (diag_line + 1 < static_cast<int>(lines.size()) ? diag_line + 1 : diag_line);
                const int end_char = (next_line == diag_line) ? static_cast<int>(src_line.size()) : 0;
                make_quickfix("Remove unused variable '" + var_name + "'", make_text_edit(diag_line, 0, next_line, end_char, ""), true);
            }

            // always offer: rename to _name (suppress warning without removing code)
            make_quickfix(
                "Suppress: rename '" + var_name + "' to '_" + var_name + "'",
                make_text_edit(diag_line, diag_col, diag_line, diag_col + static_cast<int>(var_name.size()), "_" + var_name), false
            );
        }
    }

    send_response(id, std::move(actions));
}

void NariLspServer::handle_inlay_hints(const json &id, const json &params) {
    const auto &rng = params.contains("range") ? params["range"] : json{};
    std::string uri = extract_doc_uri(params);

    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    if (!docs.count(uri)) {
        send_response(id, json::array());
        return;
    }
    const DocState &doc = docs[uri];

    const int range_start = rng.contains("start") ? rng["start"].value("line", 0) : 0;
    const int range_end = rng.contains("end") ? rng["end"].value("line", 0x7fffffff) : 0x7fffffff;

    const std::vector<std::string> lines = lsp_split_lines(doc.content);
    json hints = json::array();

    for (const auto &sym : doc.symbols) {
        // Only annotate variable declarations that have a known inferred type
        if (sym.kind != CK_Variable) {
            continue;
        }
        if (sym.inferred_type.empty()) {
            continue;
        }
        // skip parameters, they already display types in hover/signature
        if (starts_with(sym.detail, "(parameter)")) {
            continue;
        }

        const int lsp_line = sym.line - 1;
        if (lsp_line < range_start || lsp_line > range_end) {
            continue;
        }
        if (lsp_line < 0 || lsp_line >= static_cast<int>(lines.size())) {
            continue;
        }

        // Find the variable identifier position on this line (sym.col points to `let`)
        const size_t search_from = (sym.col > 0) ? static_cast<size_t>(sym.col - 1) : 0u;
        const int found_col1 = lsp_find_word_col(lines[lsp_line], sym.name, search_from);
        if (found_col1 < 0) {
            continue;
        }

        // Hint position: right after the variable name
        const int hint_col = (found_col1 - 1) + static_cast<int>(sym.name.size()); // 0-based
        json hint;
        hint["position"] = make_pos(lsp_line, hint_col);
        hint["label"] = ": " + sym.inferred_type;
        hint["kind"] = int64_t(1); // InlayHintKind.Type = 1
        hint["paddingLeft"] = true;
        hints.push_back(std::move(hint));
    }

    send_response(id, std::move(hints));
}

void NariLspServer::handle_semantic_tokens_full(const json &id, const json &params) {
    std::string uri = extract_doc_uri(params);

    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    if (!docs.count(uri)) {
        json r;
        r["data"] = json::array();
        send_response(id, std::move(r));
        return;
    }
    const DocState &doc = docs[uri];
    const std::vector<std::string> lines = lsp_split_lines(doc.content);

    // build name -> entry map
    struct NameEntry {
        int token_type;
        int priority;
        bool emit_usages;
        std::set<std::pair<int, int>> decl_pos;
    };
    std::unordered_map<std::string, NameEntry> name_map;
    name_map.reserve(doc.symbols.size() * 2);

    auto upsert = [&](const std::string &name, int tok_type, int prio, bool emit_usages, int sym_line, int sym_col) {
        auto ins = name_map.emplace(name, NameEntry{ tok_type, prio, emit_usages, {} });
        auto it = ins.first;
        bool inserted = ins.second;
        if (!inserted && prio > it->second.priority) {
            it->second.token_type = tok_type;
            it->second.priority = prio;
            it->second.emit_usages = emit_usages;
        }
        // Resolve the actual identifier column (sym_col points to `let`/`func` keyword)
        const int lsp_ln = sym_line - 1;
        if (lsp_ln >= 0 && lsp_ln < static_cast<int>(lines.size())) {
            const size_t from = (sym_col > 0) ? static_cast<size_t>(sym_col - 1) : 0u;
            const int fc = lsp_find_word_col(lines[lsp_ln], name, from);
            if (fc > 0) {
                it->second.decl_pos.insert({ lsp_ln, fc - 1 });
            }
        }
    };

    for (const auto &sym : doc.symbols) {
        switch (sym.kind) {
            case CK_Function:
                upsert(sym.name, ST_FUNCTION, 6, true, sym.line, sym.col);
                break;
            case CK_Class:
                upsert(sym.name, ST_CLASS, 5, true, sym.line, sym.col);
                break;
            case CK_Enum:
                upsert(sym.name, ST_ENUM, 4, true, sym.line, sym.col);
                break;
            case CK_Struct:
                upsert(sym.name, ST_TYPE, 3, true, sym.line, sym.col);
                break;
            case CK_Module:
                upsert(sym.name, ST_NAMESPACE, 2, true, sym.line, sym.col);
                break;
            case CK_Variable:
                if (starts_with(sym.detail, "(parameter)")) {
                    upsert(sym.name, ST_PARAM, 1, false, sym.line, sym.col);
                } else {
                    upsert(sym.name, ST_VARIABLE, 0, false, sym.line, sym.col);
                }
                break;
            default:
                break;
        }
    }

    // Also include known builtin function names (not already in name_map)
    if (builtins_ready_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(builtins_mutex_);
        for (const auto &[bname, bsym] : builtin_syms_) {
            if (bsym.kind == CK_Function) {
                name_map.emplace(bname, NameEntry{ ST_FUNCTION, 6, true, {} });
            }
        }
    }

    // scan source lines and collect tokens
    struct Token {
        int line, col, len, type, mods;
    };
    std::vector<Token> tokens;
    tokens.reserve(512);

    const auto is_id_c = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };

    for (int ln = 0; ln < static_cast<int>(lines.size()); ++ln) {
        const std::string &line_str = lines[ln];

        // Quick check: skip pure comment lines
        {
            size_t p = 0;
            while (p < line_str.size() && (line_str[p] == ' ' || line_str[p] == '\t')) {
                ++p;
            }
            if (p + 1 < line_str.size() && line_str[p] == '/' && line_str[p + 1] == '/') {
                continue;
            }
        }

        bool in_str = false; // basic single-line string-skip
        for (size_t i = 0; i < line_str.size();) {
            if (!in_str && line_str[i] == '"') {
                in_str = true;
                ++i;
                continue;
            }
            if (in_str) {
                if (line_str[i] == '\\') {
                    i += 2;
                    continue;
                }
                if (line_str[i] == '"') {
                    in_str = false;
                }
                ++i;
                continue;
            }
            // Skip line comment mid-line
            if (i + 1 < line_str.size() && line_str[i] == '/' && line_str[i + 1] == '/') {
                break;
            }

            if (!std::isalpha(static_cast<unsigned char>(line_str[i])) && line_str[i] != '_') {
                ++i;
                continue;
            }

            const size_t id_start = i;
            while (i < line_str.size() && is_id_c(line_str[i])) {
                ++i;
            }
            const size_t id_end = i;

            const std::string ident(line_str.data() + id_start, id_end - id_start);
            auto it = name_map.find(ident);
            if (it == name_map.end()) {
                continue;
            }

            const NameEntry &entry = it->second;
            const std::pair<int, int> pos = { ln, static_cast<int>(id_start) };
            const bool is_decl = entry.decl_pos.count(pos) > 0;

            if (!entry.emit_usages && !is_decl) {
                continue; // only decl positions for variables/params
            }

            tokens.push_back({ ln, static_cast<int>(id_start), static_cast<int>(id_end - id_start), entry.token_type, is_decl ? SM_DECLARATION : 0 });
        }
    }

    // Sort and deduplicate (keep first occurrence at each position)
    std::stable_sort(tokens.begin(), tokens.end(), [](const Token &a, const Token &b) { return a.line != b.line ? a.line < b.line : a.col < b.col; });
    tokens.erase(std::unique(tokens.begin(), tokens.end(), [](const Token &a, const Token &b) { return a.line == b.line && a.col == b.col; }), tokens.end());

    // Encode as LSP delta-encoded semantic tokens array
    json data = json::array();
    auto &arr = data.array_items();
    arr.reserve(tokens.size() * 5);
    int prev_ln = 0, prev_col = 0;
    for (const auto &tok : tokens) {
        const int dl = tok.line - prev_ln;
        const int dc = (dl == 0) ? (tok.col - prev_col) : tok.col;
        arr.push_back(int64_t(dl));
        arr.push_back(int64_t(dc));
        arr.push_back(int64_t(tok.len));
        arr.push_back(int64_t(tok.type));
        arr.push_back(int64_t(tok.mods));
        prev_ln = tok.line;
        prev_col = tok.col;
    }

    json result;
    result["data"] = std::move(data);
    send_response(id, std::move(result));
}

void NariLspServer::handle_type_definition(const json &id, const json &params) {
    std::string uri;
    int line, col;
    extract_doc_pos(params, uri, line, col);

    std::shared_lock<std::shared_timed_mutex> docs_lock(docs_mutex);
    if (!docs.count(uri)) {
        send_response(id, nullptr);
        return;
    }
    const DocState &doc = docs[uri];

    auto wp = word_at(doc.content, line, col);
    const std::string &word = wp.first;
    if (word.empty()) {
        send_response(id, nullptr);
        return;
    }

    // primitive types are not user-defined, so no type declaration to jump to
    static const std::unordered_set<std::string> primitives = { "string", "number", "bool", "null", "array", "object", "function", "regex" };

    // if the word is a variable, look at its inferred_type for a class name
    std::string class_name;
    for (const auto &sym : doc.symbols) {
        if (sym.name != word || sym.kind != CK_Variable) {
            continue;
        }
        if (!sym.inferred_type.empty() && !primitives.count(sym.inferred_type)) {
            class_name = sym.inferred_type;
            break;
        }
    }

    // if the word is itself a class or type name, jump to its declaration
    if (class_name.empty()) {
        for (const auto &ci : doc.classes) {
            if (ci.name == word) {
                class_name = word;
                break;
            }
        }
    }
    if (class_name.empty()) {
        for (const auto &sym : doc.symbols) {
            if (sym.name == word && (sym.kind == CK_Class || sym.kind == CK_Struct || sym.kind == CK_Enum)) {
                class_name = word;
                break;
            }
        }
    }

    if (class_name.empty()) {
        send_response(id, nullptr);
        return;
    }

    // locate the class definition
    auto send_type_loc = [&](int decl_line, int decl_col, const std::string &src_file, const std::string &fallback_uri) {
        const std::string target_uri = src_file.empty() ? fallback_uri : path_to_uri(std::filesystem::path(src_file));
        send_response(id, make_location(target_uri, std::max(0, decl_line - 1), std::max(0, decl_col - 1), static_cast<int>(class_name.size())));
    };

    // first try doc.classes (parsed class declarations)
    for (const auto &ci : doc.classes) {
        if (ci.name != class_name) {
            continue;
        }
        // find source file via symbols
        std::string src_file;
        for (const auto &sym : doc.symbols) {
            if (sym.name == class_name && sym.kind == CK_Class) {
                src_file = sym.source_file;
                break;
            }
        }
        send_type_loc(ci.line, ci.col, src_file, uri);
        return;
    }

    // fall back to the symbol table (enum / type aliases defined in stdlib or builtins)
    for (const auto &sym : doc.symbols) {
        if (sym.name == class_name && (sym.kind == CK_Enum || sym.kind == CK_Struct || sym.kind == CK_Class)) {
            send_type_loc(sym.line, sym.col, sym.source_file, uri);
            return;
        }
    }

    // check builtins
    if (builtins_ready_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(builtins_mutex_);
        auto bit = builtin_syms_.find(class_name);
        if (bit != builtin_syms_.end() && !builtin_decls_uri_.empty()) {
            send_type_loc(bit->second.line, bit->second.col, bit->second.source_file, builtin_decls_uri_);
            return;
        }
    }

    send_response(id, nullptr);
}
