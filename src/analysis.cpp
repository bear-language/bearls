//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan

#include "analysis.hpp"
#include "compiler/diagnostics/error_codes.h"
#include "compiler/diagnostics/error_list.h"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/parser/token_eaters.h"
#include "compiler/token.h"
#include "utils/vector.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>

namespace lsp {

namespace {

/// guards chain walks against a malformed (cyclic) diagnostic chain
constexpr size_t MAX_DIAGNOSTIC_CHAIN_LEN = 64;

constexpr bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

constexpr bool is_ident_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c) || c == '_';
}

/// the token type bearc lexes `word` as (an identifier, keyword, builtin type, literal, ...)
token_type_e token_type_of(std::string_view word) {
    src_loc_t loc{};
    return token_build(word.data(), word.size(), &loc).type;
}

/// where the whitespace that ends at `end` starts
size_t skip_whitespace_left(std::string_view src, size_t end) {
    while (end > 0 && is_whitespace(src[end - 1])) {
        --end;
    }
    return end;
}

std::vector<const char*> argv_of(const std::vector<std::string>& args) {
    std::vector<const char*> argv;
    argv.reserve(args.size());
    for (const std::string& arg : args) {
        argv.push_back(arg.c_str());
    }
    return argv;
}

DiagnosticSeverity severity_of(hir::diag_type type) noexcept {
    switch (type) {
    case hir::diag_type::error:
        return DiagnosticSeverity::error;
    case hir::diag_type::warning:
        return DiagnosticSeverity::warning;
    case hir::diag_type::note:
        return DiagnosticSeverity::information;
    case hir::diag_type::help:
        return DiagnosticSeverity::hint;
    }
    return DiagnosticSeverity::error;
}

DiagnosticSeverity severity_of(error_diag_type_e type) noexcept {
    switch (type) {
    case DIAG_TYPE_ERROR:
        return DiagnosticSeverity::error;
    case DIAG_TYPE_WARNING:
        return DiagnosticSeverity::warning;
    case DIAG_TYPE_NOTE:
        return DiagnosticSeverity::information;
    case DIAG_TYPE_HELP:
        return DiagnosticSeverity::hint;
    }
    return DiagnosticSeverity::error;
}

/// appends that a fix is available to the message of an error or warning that has one
void mark_if_fixable(Diagnostic& diag) {
    // not hints, those are the fixes themselves
    const bool is_problem = diag.severity == DiagnosticSeverity::error
                            || diag.severity == DiagnosticSeverity::warning;
    if (!is_problem || diag.fixes.empty()) {
        return;
    }
    // brackets after parentheses (e.g. a subcode's), so the two don't run together
    diag.message += diag.message.ends_with(')') ? " [fix available]" : " (fix available)";
}

/// byte offset of a pointer into src (e.g. a token's start), clamped to src
size_t offset_in(std::string_view src, const char* p) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(src.data());
    const auto at = reinterpret_cast<uintptr_t>(p);
    return at < base ? 0 : std::min(static_cast<size_t>(at - base), src.size());
}

/// finds name as a whole identifier within src[start, start + len)
std::optional<size_t> find_identifier(std::string_view src, size_t start, size_t len,
                                      std::string_view name) noexcept {
    if (name.empty() || start >= src.size()) {
        return std::nullopt;
    }
    const std::string_view haystack = src.substr(start, len);
    for (size_t at = haystack.find(name); at != std::string_view::npos;
         at = haystack.find(name, at + 1)) {
        const size_t end = at + name.size();
        const bool starts_word = at == 0 || !is_ident_char(haystack[at - 1]);
        const bool ends_word = end == haystack.size() || !is_ident_char(haystack[end]);
        if (starts_word && ends_word) {
            return start + at;
        }
    }
    return std::nullopt;
}

constexpr bool same_span(hir::Span a, hir::Span b) noexcept {
    return a.file_id == b.file_id && a.start == b.start && a.len == b.len;
}

/// notes bearc appends to a chain to point at the code that asked for the code containing an error
/// - not in_generic_instantiation_of_type, whose span is the generic's declaration
constexpr bool is_instantiation_note(hir::diag_code code) noexcept {
    return code == hir::diag_code::in_generic_instantiation_requested_here
           || code == hir::diag_code::in_generic_instantiated_here
           || code == hir::diag_code::called_here;
}

bool same_start(const Location& a, const Location& b) noexcept {
    return a.uri == b.uri && a.range.start.line == b.range.start.line
           && a.range.start.character == b.range.start.character;
}

/// the source text from first through last
std::string_view text_of(const token_t* first, const token_t* last) noexcept {
    return {first->start, static_cast<size_t>(last->start + last->len - first->start)};
}

/// a `(` group: where it opens and closes, and the commas directly in it
struct Parens {
    size_t open;
    size_t close{std::string_view::npos};
    std::vector<size_t> commas;
};

/// the `(` groups in src[0, until), skipping strings, chars, and comments
/// - closed gets the ones that close, in the order they close, and open the ones still open at
/// until, innermost last
void scan_parens(std::string_view src, size_t until, std::vector<Parens>& closed,
                 std::vector<Parens>& open) {
    // the brackets around the current position, each `(` having its group in open
    std::vector<char> brackets;
    until = std::min(until, src.size());
    for (size_t i = 0; i < until; ++i) {
        const char c = src[i];
        if (c == '/' && i + 1 < until && src[i + 1] == '/') {
            i = std::min(src.find('\n', i), until);
        } else if (c == '"' || c == '\'') {
            for (++i; i < until && src[i] != c && src[i] != '\n'; ++i) {
                i += static_cast<size_t>(src[i] == '\\');
            }
        } else if (c == '(' || c == '[' || c == '{') {
            brackets.push_back(c);
            if (c == '(') {
                open.push_back(Parens{.open = i});
            }
        } else if (c == ')' || c == ']' || c == '}') {
            const char opener = c == ')' ? '(' : (c == ']' ? '[' : '{');
            // while typing, brackets can be unbalanced, so close back to the nearest match
            if (!std::ranges::contains(brackets, opener)) {
                continue;
            }
            for (; brackets.back() != opener; brackets.pop_back()) {
                if (brackets.back() == '(') {
                    open.pop_back();
                }
            }
            brackets.pop_back();
            if (c == ')') {
                open.back().close = i;
                closed.push_back(std::move(open.back()));
                open.pop_back();
            }
        } else if (c == ',' && !brackets.empty() && brackets.back() == '(') {
            open.back().commas.push_back(i);
        }
    }
}

/// a function's declaration, as it's called
struct Signature {
    std::string label;
    /// each parameter as written
    std::vector<std::string> params;
    std::vector<std::string> names;
    /// the last parameter is a pack, taking the rest of the arguments
    bool pack{false};
};

/// node's signature, leaving out self when it's a method call's receiver, or naming it when it's
/// an explicit argument to an `mt`
Signature signature_of(const ast_stmt_t* node, bool method) {
    const ast_stmt_fn_decl_t& fn
        = node->type == AST_STMT_FN_DECL ? *node->stmt.fn_decl : *node->stmt.fn_prototype;
    const bool mt = fn.kw->type == TOK_MT;
    Signature sig;
    if (mt && !method) {
        sig.params.emplace_back(fn.is_mut ? "&mut Self self" : "&Self self");
        sig.names.emplace_back("self");
    }
    for (size_t i = method && !mt ? 1 : 0; i < fn.params.len; ++i) {
        const ast_param_t* param = fn.params.start[i];
        sig.params.emplace_back(text_of(param->first, param->last));
        sig.names.emplace_back(param->name ? text_of(param->name, param->name) : "");
        sig.pack = param->pack;
    }

    sig.label
        = std::string{text_of(fn.kw, fn.kw)} + (fn.is_mut ? " mut " : " ")
          + std::string{text_of(fn.name.start[fn.name.len - 1], fn.name.start[fn.name.len - 1])};
    for (size_t i = 0; fn.is_generic && i < fn.generic_params.len; ++i) {
        const ast_generic_parameter_t* param = fn.generic_params.start[i];
        sig.label += (i == 0 ? "<" : ", ") + std::string{text_of(param->first, param->last)};
        sig.label += i + 1 == fn.generic_params.len ? ">" : "";
    }
    sig.label += "(";
    for (size_t i = 0; i < sig.params.size(); ++i) {
        sig.label += (i == 0 ? "" : ", ") + sig.params[i];
    }
    sig.label += ")";
    if (fn.return_type) {
        sig.label += std::string{" "}
                     + token_to_string_map()[fn.discardable ? TOK_DISCARD_RARROW : TOK_RARROW] + " "
                     + std::string{text_of(fn.return_type->first, fn.return_type->last)};
    }
    return sig;
}

} // namespace

DocComments scan_doc_comments(std::string_view src) {
    DocComments out;
    std::string block;
    bool in_block = false;
    uint32_t line = 0;
    for (size_t start = 0; start <= src.size(); ++line) {
        const size_t newline = src.find('\n', start);
        const size_t end = newline == std::string_view::npos ? src.size() : newline;
        std::string_view content = src.substr(start, end - start);
        if (content.ends_with('\r')) {
            content.remove_suffix(1);
        }
        const size_t indent = content.find_first_not_of(" \t");
        const std::string_view comment
            = indent == std::string_view::npos ? std::string_view{} : content.substr(indent);
        // four or more slashes is an ordinary comment (e.g. a //////// separator)
        if (comment.starts_with("///") && !comment.starts_with("////")) {
            std::string_view text = comment.substr(3);
            if (text.starts_with(' ')) {
                text.remove_prefix(1);
            }
            if (in_block) {
                block += '\n';
            }
            block += text;
            in_block = true;
        } else if (in_block) {
            out.emplace(line - 1, std::move(block));
            block.clear();
            in_block = false;
        }
        start = end + 1;
    }
    if (in_block) {
        out.emplace(line - 1, std::move(block));
    }
    return out;
}

std::vector<std::string> single_file_args(std::string_view root_path,
                                          const AnalysisOptions& options) {
    std::vector<std::string> args;
    args.reserve(3 + options.import_paths.size() + options.extra_args.size());
    args.emplace_back("bearc"); // argv[0], skipped by bearc's arg parser
    args.emplace_back(root_path);
    if (!options.import_paths.empty()) {
        args.emplace_back("-I");
        args.insert(args.end(), options.import_paths.begin(), options.import_paths.end());
    }
    args.insert(args.end(), options.extra_args.begin(), options.extra_args.end());
    args.emplace_back("--lib"); // cuz for ls purposes warnings about `main` in random files are
                                // gonna get annoying
    return args;
}

std::optional<ScopedIdentifier> scoped_identifier_at(std::string_view src, size_t offset) {
    offset = std::min(offset, src.size());
    // a cursor just past the end of an identifier still refers to it
    if ((offset == src.size() || !is_ident_char(src[offset])) && offset > 0
        && is_ident_char(src[offset - 1])) {
        --offset;
    }
    if (offset == src.size() || !is_ident_char(src[offset])) {
        return std::nullopt;
    }

    size_t start = offset;
    while (start > 0 && is_ident_char(src[start - 1])) {
        --start;
    }
    size_t end = offset;
    while (end < src.size() && is_ident_char(src[end])) {
        ++end;
    }
    if (is_digit(src[start])) {
        return std::nullopt; // number literal
    }

    ScopedIdentifier ident{
        .components = {std::string{src.substr(start, end - start)}},
        .start = start,
        .len = end - start,
    };

    // walk left across `qualifier..` prefixes, token by token like bearc's parse_id_token_slice
    // (so whitespace between tokens doesn't matter)
    size_t leftmost = start;
    while (true) {
        const size_t dots_end = skip_whitespace_left(src, leftmost);
        size_t dots_start = dots_end;
        while (dots_start > 0 && src[dots_start - 1] == '.') {
            --dots_start;
        }
        // bearc lexes a run of dots greedily into `...`s, so only what's left over can be a `.`
        // or a `..`
        switch ((dots_end - dots_start) % 3) {
        case 0:
            return ident; // no dots, or `...` (a range or pack expansion) before the identifier
        case 1:           // member access, which sema resolves
            if (ident.components.size() != 1) {
                return std::nullopt;
            }
            ident.member = true;
            return ident;
        default:
            break; // `..`
        }

        const size_t prev_end = skip_whitespace_left(src, dots_start);
        size_t prev_start = prev_end;
        while (prev_start > 0 && is_ident_char(src[prev_start - 1])) {
            --prev_start;
        }
        if (prev_start > 0 && src[prev_start - 1] == '@') {
            --prev_start; // `@` keywords, e.g. `@sizeof`
        }
        const std::string_view prev = src.substr(prev_start, prev_end - prev_start);
        const token_type_e prev_type = prev.empty() ? TOK_INDETERMINATE : token_type_of(prev);

        if (token_is_builtin_type_or_id(prev_type)) {
            ident.components.emplace(ident.components.begin(), prev);
            leftmost = prev_start;
            continue;
        }
        // after any other expression bearc parses `..` as a mistyped range, so the identifier
        // starts its own path
        const char prev_char = prev_end == 0 ? '\0' : src[prev_end - 1];
        if (token_is_literal(prev_type) || prev_char == ')' || prev_char == ']' || prev_char == '"'
            || prev_char == '\'') {
            return ident;
        }
        // otherwise it's a leading `..`, which only starts a path before an identifier (see
        // parser_peek_starts_id_slice), and roots it at the root scope (see scoped_look_up_start)
        if (token_type_of(ident.components.front()) == TOK_IDENTIFIER) {
            ident.components.emplace(ident.components.begin(), "..");
        }
        return ident;
    }
}

Analysis::Analysis(std::vector<std::string> args, std::span<const hir::SourceOverlay> overlays)
    : arg_storage{std::move(args)}, db{argv_of(arg_storage), overlays} {}

bool Analysis::includes_file(std::string_view path) const {
    return db.file_id_for_path(path).has_value();
}

const LineIndex& Analysis::line_index(hir::FileId fid) {
    return line_indices.try_emplace(fid.raw(), db.file_source(fid)).first->second;
}

const DocComments& Analysis::doc_comments(hir::FileId fid) {
    auto it = file_doc_comments.find(fid.raw());
    if (it == file_doc_comments.end()) {
        it = file_doc_comments.emplace(fid.raw(), scan_doc_comments(db.file_source(fid))).first;
    }
    return it->second;
}

std::vector<Diagnostic> Analysis::diagnostics(std::string_view path, PositionEncoding enc) {
    std::vector<Diagnostic> out;
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return out;
    }
    const hir::FileId fid = maybe_fid.as_id();

    // parser diagnostics live on the file's ast, independent of the hir::Context
    const compiler_error_list_t& parser_errors = db.parser_diagnostics_for_file(fid);
    const size_t parser_error_count = vector_size(&parser_errors.list_vec);
    out.reserve(parser_error_count);
    for (size_t i = 0; i < parser_error_count; ++i) {
        out.push_back(diagnostic_for_parser_error(
            fid, enc,
            *static_cast<const compiler_error_t*>(vector_at(&parser_errors.list_vec, i))));
    }

    // hir (semantic) diagnostics, without chains that duplicate one another
    // - ids are copied out since building messages goes back through the Context
    std::vector<hir::DiagnosticId> hir_diagnostic_ids;
    for (const hir::DiagnosticId did : db.unique_diagnostics_for_file(fid)) {
        hir_diagnostic_ids.push_back(did);
    }
    for (const hir::DiagnosticId did : hir_diagnostic_ids) {
        append_diagnostics_for_hir_error(enc, did, out);
    }
    std::ranges::for_each(out, mark_if_fixable);

    // in source order, where a parser diagnostic sharing a span with a hir diagnostic stays ahead
    // of it (the sort is stable and parser diagnostics were added first) so it's shown on top
    std::ranges::stable_sort(out, [](const Diagnostic& a, const Diagnostic& b) {
        return std::tie(a.range.start.line, a.range.start.character, a.range.end.line,
                        a.range.end.character)
               < std::tie(b.range.start.line, b.range.start.character, b.range.end.line,
                          b.range.end.character);
    });
    return out;
}

[[nodiscard]] Diagnostic Analysis::diagnostic_for_parser_error(hir::FileId fid,
                                                               PositionEncoding enc,
                                                               const compiler_error_t& err) {
    const std::string_view src = db.file_source(fid);
    const LineIndex& lines = line_index(fid);
    size_t start = 0;
    size_t end = 0;
    if (err.start_tkn) {
        const token_t* last = err.end_tkn ? err.end_tkn : err.start_tkn;
        start = offset_in(src, err.start_tkn->start);
        end = std::max(start, offset_in(src, last->start + last->len));
    }
    return Diagnostic{
        .range = lines.range_of(start, end - start, enc),
        .severity = severity_of(error_diagnostic_type(err.error_code)),
        .message = ContextDatabase::message_for_parser_diagnostic(err),
        .related_information = {},
        .fixes = {},
    };
}

hir::DiagnosticId Analysis::chain_head(hir::DiagnosticId did) const {
    for (size_t i = 0; i < MAX_DIAGNOSTIC_CHAIN_LEN && db.diagnostic(did).prev.has_value(); ++i) {
        did = db.diagnostic(did).prev.as_id();
    }
    return did;
}

hir::DiagnosticId Analysis::chain_anchor(hir::DiagnosticId head) const {
    hir::DiagnosticId anchor = head;
    hir::OptId<hir::DiagnosticId> curr = head;
    for (size_t i = 0; i < MAX_DIAGNOSTIC_CHAIN_LEN && curr.has_value(); ++i) {
        const hir::Diagnostic& member = db.diagnostic(curr.as_id());
        // later notes are further out, the last one is where the user's own code asked for it
        if (is_instantiation_note(member.code) && !member.span.is_generated()
            && !db.file_is_intrinsic(member.span.file_id)) {
            anchor = curr.as_id();
        }
        curr = member.next;
    }
    return anchor;
}

void Analysis::append_diagnostics_for_hir_error(PositionEncoding enc, hir::DiagnosticId did,
                                                std::vector<Diagnostic>& out) {
    const hir::DiagnosticId head = chain_head(did);
    const hir::DiagnosticId anchor = chain_anchor(head);

    if (did == anchor) {
        // the chain's primary diagnostic: the head's message, but reported where the generic was
        // instantiated / the compt function was called (if anywhere), the head is still reported
        // inside the body below
        const hir::Span span = db.diagnostic(anchor).span;
        std::string message = message_for(head);
        if (anchor != head) {
            message += '\n';
            message += message_for(anchor);
        }
        Diagnostic diag{
            .range = line_index(span.file_id).range_of(span.start, span.len, enc),
            .severity = severity_of(db.diagnostic(head).type),
            .message = std::move(message),
            .related_information = {},
            .fixes = {},
        };
        add_chain(head, anchor, enc, diag);
        out.push_back(std::move(diag));
        return;
    }

    const hir::Diagnostic& diag = db.diagnostic(did);
    // anything but a note/help that follows another diagnostic in its chain is reported on its own
    // - this includes a head whose chain is anchored elsewhere, so an error inside a generic /
    // compt function's body shows up both there and where it was instantiated / called
    if (!is_secondary_in_chain(did)) {
        const hir::Span span = diag.span;
        Diagnostic primary{
            .range = line_index(span.file_id).range_of(span.start, span.len, enc),
            .severity = severity_of(diag.type),
            .message = message_for(did),
            .related_information = {},
            .fixes = {},
        };
        add_chain(head, did, enc, primary);
        out.push_back(std::move(primary));
        return;
    }

    // notes are only related information on the chain's primary diagnostic, but a help pointing
    // somewhere else than the diagnostic it belongs to is also reported on its own, so it's visible
    // where it applies (it stays related information / a fix on that diagnostic too)
    if (diag.type != hir::diag_type::help) {
        return;
    }
    // the help belongs to the closest diagnostic before it that's reported in its own right
    hir::DiagnosticId parent = diag.prev.as_id();
    for (size_t i = 0;
         i < MAX_DIAGNOSTIC_CHAIN_LEN && parent != head && is_secondary_in_chain(parent); ++i) {
        parent = db.diagnostic(parent).prev.as_id();
    }
    const hir::DiagnosticId reported_parent = parent == head ? anchor : parent;
    if (same_span(diag.span, db.diagnostic(parent).span)
        || same_span(diag.span, db.diagnostic(reported_parent).span)) {
        return;
    }
    const std::optional<Location> loc = location_of(diag.span, enc);
    if (!loc) {
        return;
    }
    Diagnostic help{
        .range = loc->range,
        .severity = DiagnosticSeverity::hint,
        .message = message_for(did),
        .related_information = {},
        .fixes = {},
    };
    add_fixes(did, *loc, help.message, help.fixes);
    if (std::optional<Location> parent_loc
        = location_of(db.diagnostic(reported_parent).span, enc)) {
        help.related_information.push_back(DiagnosticRelatedInformation{
            .location = *std::move(parent_loc),
            .message = message_for(parent),
        });
    }
    out.push_back(std::move(help));
}

bool Analysis::is_secondary_in_chain(hir::DiagnosticId did) const {
    const hir::Diagnostic& diag = db.diagnostic(did);
    return diag.prev.has_value()
           && (diag.type == hir::diag_type::note || diag.type == hir::diag_type::help);
}

void Analysis::add_chain(hir::DiagnosticId head, hir::DiagnosticId reported_at,
                         PositionEncoding enc, Diagnostic& out) {
    hir::OptId<hir::DiagnosticId> curr = head;
    for (size_t i = 0; i < MAX_DIAGNOSTIC_CHAIN_LEN && curr.has_value(); ++i) {
        const hir::DiagnosticId member = curr.as_id();
        const hir::Span span = db.diagnostic(member).span;
        curr = db.diagnostic(member).next;
        if (member == reported_at) {
            continue;
        }
        std::optional<Location> loc = location_of(span, enc);
        if (!loc) {
            continue;
        }
        std::string message = message_for(member);
        add_fixes(member, *loc, message, out.fixes);
        out.related_information.push_back(DiagnosticRelatedInformation{
            .location = *std::move(loc),
            .message = std::move(message),
        });
    }
}

std::string Analysis::message_for(hir::DiagnosticId did) {
    std::string message = db.message_for_diagnostic(did);
    if (const auto* sc = std::get_if<hir::DiagnosticSubCode>(&db.diagnostic(did).value)) {
        message += " (";
        message += hir::Diagnostic::message_for_code(sc->sub_code);
        message += ')';
    }
    return message;
}

std::vector<std::string> Analysis::fix_texts(hir::DiagnosticId did) {
    const hir::Diagnostic& diag = db.diagnostic(did);
    if (diag.code == hir::diag_code::remove) {
        return {std::string{}};
    }
    if (diag.code != hir::diag_code::replace_with
        && diag.code != hir::diag_code::did_you_mean_colon) {
        return {};
    }
    // copied out, stringifying a type goes back through the Context
    const hir::DiagnosticMessageValue value = diag.message_value;
    if (const auto* d = std::get_if<hir::DiagnosticSymbolAfterMessage>(&value)) {
        return {std::string{db.symbol(d->sid)}};
    }
    if (const auto* d = std::get_if<hir::DiagnosticIdentifierAfterMessage>(&value)) {
        std::string text;
        for (hir::HirSize i = 0; i < d->sid_slice.len(); ++i) {
            if (i != 0) {
                text += "..";
            }
            text += db.symbol(d->sid_slice.get(i));
        }
        return {std::move(text)};
    }
    if (const auto* d = std::get_if<hir::DiagnosticTypeAfterMessage>(&value)) {
        std::vector<std::string> texts{db.type_to_string_as_mentioned(d->tid)};
        if (std::string canonical = db.type_to_string_canonical(d->tid); canonical != texts[0]) {
            texts.push_back(std::move(canonical));
        }
        return texts;
    }
    if (const auto* d = std::get_if<hir::DiagnosticCanonicalTypeAfterMessage>(&value)) {
        return {db.type_to_string_canonical(d->tid)};
    }
    return {};
}

void Analysis::add_fixes(hir::DiagnosticId did, const Location& loc, const std::string& message,
                         std::vector<DiagnosticFix>& out) {
    std::vector<std::string> texts = fix_texts(did);
    for (std::string& text : texts) {
        out.push_back(DiagnosticFix{
            .title = texts.size() == 1 ? message : "replace with `" + text + '`',
            .location = loc,
            .new_text = std::move(text),
        });
    }
}

std::optional<std::pair<ScopedIdentifier, hir::Span>>
Analysis::identifier_at(hir::FileId fid, Position pos, PositionEncoding enc) {
    std::optional<ScopedIdentifier> ident
        = scoped_identifier_at(db.file_source(fid), line_index(fid).offset_of(pos, enc));
    if (!ident) {
        return std::nullopt;
    }
    const hir::Span span = span_at(fid, ident->start, ident->len);
    return std::pair{*std::move(ident), span};
}

hir::Span Analysis::span_at(hir::FileId fid, size_t start, size_t len) {
    hir::Span span = hir::Span::generated();
    span.file_id = fid;
    span.start = static_cast<hir::HirSize>(start);
    span.len = static_cast<hir::HirSize>(len);
    const Position byte_pos = line_index(fid).position_of(start, PositionEncoding::utf8);
    span.line = byte_pos.line;
    span.col = byte_pos.character;
    return span;
}

std::optional<Analysis::Resolved> Analysis::resolve(hir::FileId fid, Position pos,
                                                    PositionEncoding enc) {
    std::optional<std::pair<ScopedIdentifier, hir::Span>> found = identifier_at(fid, pos, enc);
    if (!found) {
        return std::nullopt;
    }
    auto& [ident, span] = *found;
    if (ident.member) {
        const hir::OptId<hir::DefId> maybe_did = member_def_at(span);
        return Resolved{
            .ident = std::move(ident),
            .span = span,
            .defs = {.variable = maybe_did.has_value() ? std::optional{db.def(maybe_did.as_id())}
                                                       : std::nullopt},
            .ids = {.variable_id = maybe_did},
        };
    }
    // the span serves to find the innermost scope enclosing the identifier
    ContextDatabase::DefQueryResult defs = db.query_def(span, ident.components);
    const ContextDatabase::DefIdQueryResult ids = db.query_def_id(span, ident.components);
    return Resolved{.ident = std::move(ident), .span = span, .defs = std::move(defs), .ids = ids};
}

hir::OptId<hir::DefId> Analysis::member_def_at(hir::Span span) {
    const hir::SpanIndexEntry<hir::ExecId>* entry = db.exec_for_span(span);
    if (!entry) {
        return {};
    }
    const hir::Exec& exec = db.exec(entry->id);
    hir::OptId<hir::DefId> maybe_did{};
    if (exec.holds<hir::ExecMemberAccess>()) {
        maybe_did = exec.as<hir::ExecMemberAccess>().member;
    } else if (exec.holds<hir::ExecFnPtr>()) {
        maybe_did = exec.as<hir::ExecFnPtr>().func_def_id;
    }
    // the innermost exec can be one the member is only part of (e.g. an expression it's in)
    const std::string_view name = db.file_source(span.file_id).substr(span.start, span.len);
    if (maybe_did.empty() || db.symbol(db.def(maybe_did.as_id()).name) != name) {
        return {};
    }
    return maybe_did;
}

std::optional<Analysis::Callee> Analysis::callee_at(hir::FileId fid, size_t open) {
    const std::string_view src = db.file_source(fid);
    size_t end = skip_whitespace_left(src, open);
    // past explicit generic args, e.g. `f::<i32>(`
    if (end > 0 && src[end - 1] == '>') {
        size_t depth = 0;
        do {
            --end;
            depth += src[end] == '>' ? 1 : 0;
            depth -= src[end] == '<' ? 1 : 0;
        } while (end > 0 && depth != 0);
        end = skip_whitespace_left(src, end);
        if (end >= 2 && src.substr(end - 2, 2) == "::") {
            end = skip_whitespace_left(src, end - 2);
        }
    }
    if (end == 0 || !is_ident_char(src[end - 1])) {
        return std::nullopt;
    }
    const std::optional<ScopedIdentifier> ident = scoped_identifier_at(src, end - 1);
    if (!ident || (ident->start > 0 && src[ident->start - 1] == '@')) {
        return std::nullopt;
    }
    // a declaration's name, e.g. `fn f(` or `mt mut f(`
    if (ident->components.size() == 1) {
        const size_t word_end = skip_whitespace_left(src, ident->start);
        size_t word_start = word_end;
        while (word_start > 0 && is_ident_char(src[word_start - 1])) {
            --word_start;
        }
        const token_type_e word = token_type_of(src.substr(word_start, word_end - word_start));
        if (word == TOK_FN || word == TOK_MT || word == TOK_MUT) {
            return std::nullopt;
        }
    }

    const hir::Span span = span_at(fid, ident->start, ident->len);
    hir::OptId<hir::DefId> did{};
    if (!ident->member) {
        did = db.query_def_id(span, ident->components).variable_id;
    } else if (did = member_def_at(span); did.empty()) {
        // while the call doesn't parse, there's no exec, so look it up on the owner's type
        const hir::OptId<hir::TypeId> owner
            = owner_type(fid, skip_whitespace_left(src, ident->start) - 1);
        for (const hir::DefId member :
             owner.has_value() ? db.members_at(owner.as_id(), span) : std::vector<hir::DefId>{}) {
            if (db.symbol(db.def(member).name) == ident->components.back()) {
                did = member;
                break;
            }
        }
    }
    const ast_stmt_t* node = did.has_value() ? db.def_ast_node(did.as_id()) : nullptr;
    if (!node || (node->type != AST_STMT_FN_DECL && node->type != AST_STMT_FN_PROTOTYPE)) {
        return std::nullopt;
    }
    return Callee{.did = did.as_id(), .method = ident->member};
}

const hir::SpanIndexEntry<hir::DefId>* Analysis::var_decl_at(hir::Span span) {
    if (db.file_source(span.file_id).substr(span.start, span.len) != "var") {
        return nullptr;
    }
    // a `var` is only ever in a declaration, which is the innermost def around it
    const hir::SpanIndexEntry<hir::DefId>* entry = db.def_for_span(span);
    return entry && db.def(entry->id).holds<hir::DefVariable>() ? entry : nullptr;
}

std::optional<DiagnosticFix> Analysis::explicit_type_fix(std::string_view path, Position pos,
                                                         PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return std::nullopt;
    }
    const auto found = identifier_at(maybe_fid.as_id(), pos, enc);
    const std::optional<std::string> type = found ? explicit_type_at(found->second) : std::nullopt;
    const std::optional<Location> loc = type ? location_of(found->second, enc) : std::nullopt;
    if (!loc) {
        return std::nullopt;
    }
    return DiagnosticFix{
        .title = "replace `var` with `" + *type + "`", .location = *loc, .new_text = *type};
}

std::optional<std::string> Analysis::explicit_type_at(hir::Span span) {
    const hir::SpanIndexEntry<hir::DefId>* decl = var_decl_at(span);
    if (!decl || decl->dirty()) {
        return std::nullopt;
    }
    // a `mut` is written after the `var`, so it isn't part of what replaces it
    return db.type_to_string_at(db.with_mut(db.def(decl->id).as<hir::DefVariable>().type_id, false),
                                span);
}

hir::OptId<hir::TypeId> Analysis::owner_type(hir::FileId fid, size_t dot) {
    if (dot == 0) {
        return {};
    }
    const hir::SpanIndexEntry<hir::ExecId>* entry = db.exec_for_span(span_at(fid, dot - 1, 1));
    if (entry && entry->span.start + entry->span.len == dot) {
        return entry->dirty() ? hir::OptId<hir::TypeId>{} : db.type_of_exec(entry->id);
    }
    // while the access doesn't parse, there's no exec, but a variable still has its type
    const std::optional<ScopedIdentifier> ident
        = scoped_identifier_at(db.file_source(fid), dot - 1);
    if (!ident || ident->member) {
        return {};
    }
    const hir::OptId<hir::DefId> did
        = db.query_def_id(span_at(fid, ident->start, ident->len), ident->components).variable_id;
    if (did.empty() || !db.def(did.as_id()).holds<hir::DefVariable>()) {
        return {};
    }
    return db.def(did.as_id()).as<hir::DefVariable>().type_id;
}

/// how an editor shows a completion of def
std::optional<CompletionItemKind> completion_kind(const hir::Def& def, const ast_stmt_t* node,
                                                  bool member) {
    if (def.holds<hir::DefVariable>()) {
        return member ? CompletionItemKind::field : CompletionItemKind::variable;
    }
    if (def.holds<hir::DefDeftype>()) {
        return CompletionItemKind::type_parameter;
    }
    // unresolved defs only have their declarations
    switch (node ? node->type : AST_STMT_INVALID) {
    case AST_STMT_FN_DECL:
    case AST_STMT_FN_PROTOTYPE:
        return member ? CompletionItemKind::method : CompletionItemKind::function;
    case AST_STMT_VAR_DECL:
    case AST_STMT_VAR_INIT_DECL:
        return member ? CompletionItemKind::field : CompletionItemKind::variable;
    case AST_STMT_STRUCT_DEF:
    case AST_STMT_UNION_DEF:
        return CompletionItemKind::struct_;
    case AST_STMT_VARIANT_DEF:
        return CompletionItemKind::enum_;
    case AST_STMT_VARIANT_FIELD_DECL:
        return CompletionItemKind::enum_member;
    case AST_STMT_CONTRACT_DEF:
        return CompletionItemKind::interface;
    case AST_STMT_DEFTYPE:
        return CompletionItemKind::type_parameter;
    case AST_STMT_MODULE:
    case AST_STMT_FILE:
        return CompletionItemKind::module;
    default:
        return std::nullopt;
    }
}

/// where the string literal a position is in starts (past its quote), if its line starts with
/// `import`
std::optional<size_t> import_path_start(std::string_view src, size_t cursor) {
    constexpr std::string_view IMPORT = "import";
    size_t at = src.substr(0, cursor).rfind('\n') + 1; // 0 for the first line
    while (at < cursor && is_whitespace(src[at])) {
        ++at;
    }
    const std::string_view line = src.substr(at, cursor - at);
    if (!line.starts_with(IMPORT) || line.size() == IMPORT.size()
        || is_ident_char(line[IMPORT.size()]) || std::ranges::count(line, '"') % 2 == 0) {
        return std::nullopt;
    }
    return at + line.rfind('"') + 1;
}

std::vector<CompletionItem> Analysis::import_completion(hir::FileId fid, std::string_view dir,
                                                        size_t start, size_t cursor,
                                                        PositionEncoding enc) {
    namespace fs = std::filesystem;
    const Range typed = line_index(fid).range_of(start, cursor - start, enc);
    std::vector<CompletionItem> items;
    std::unordered_set<std::string> seen;
    for (const fs::path& base : db.import_dirs_for(fid)) {
        std::error_code err;
        for (fs::directory_iterator it{base / dir, err}; !err && it != fs::directory_iterator{};
             it.increment(err)) {
            std::error_code ignored;
            const bool folder = it->is_directory(ignored);
            std::string name = it->path().filename().string();
            if (name.starts_with('.') || (!folder && it->path().extension() != ".br")) {
                continue;
            }
            name += folder ? "/" : "";
            // the same path in a later directory is the same thing to type
            if (seen.insert(name).second) {
                items.push_back(CompletionItem{.label = std::move(name),
                                               .kind = folder ? CompletionItemKind::folder
                                                              : CompletionItemKind::file,
                                               .replaces = typed});
            }
        }
    }
    return items;
}

std::vector<CompletionItem> Analysis::completion(std::string_view path, Position pos,
                                                 PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return {};
    }
    const hir::FileId fid = maybe_fid.as_id();
    const std::string_view src = db.file_source(fid);
    const size_t cursor
        = std::min(static_cast<size_t>(line_index(fid).offset_of(pos, enc)), src.size());
    if (const std::optional<size_t> path_start = import_path_start(src, cursor)) {
        const std::string_view path_typed = src.substr(*path_start, cursor - *path_start);
        const size_t dir_len = path_typed.rfind('/') + 1; // 0 when there's no directory yet
        return import_completion(fid, path_typed.substr(0, dir_len), *path_start + dir_len, cursor,
                                 enc);
    }
    // these only trigger completion for the sake of imports
    if (cursor > 0 && (src[cursor - 1] == '"' || src[cursor - 1] == '/')) {
        return {};
    }
    size_t start = cursor;
    while (start > 0 && is_ident_char(src[start - 1])) {
        --start;
    }
    if (start > 0 && src[start - 1] == '@') {
        // editors differ on whether the `@` is part of the word, so replace it explicitly
        const Range typed = line_index(fid).range_of(start - 1, cursor - start + 1, enc);
        std::vector<CompletionItem> builtins;
        for (const std::string_view name : ContextDatabase::builtin_names()) {
            builtins.push_back(
                CompletionItem{.label = std::string{name},
                               .kind = CompletionItemKind::keyword,
                               .documentation = ContextDatabase::builtin_doc(name).value_or(""),
                               .replaces = typed});
        }
        return builtins;
    }
    const hir::Span at = span_at(fid, start, 0);
    const bool member = start > 0 && src[start - 1] == '.' && (start == 1 || src[start - 2] != '.');
    std::vector<hir::DefId> dids;
    if (member) {
        const hir::OptId<hir::TypeId> owner = owner_type(fid, start - 1);
        dids = owner.has_value() ? db.members_at(owner.as_id(), at) : dids;
    } else if (start >= 3 && src.substr(start - 2, 2) == "..") {
        // the path ends with the identifier right before the `..`
        const std::optional<ScopedIdentifier> qualifier = scoped_identifier_at(src, start - 3);
        if (qualifier && !qualifier->member) {
            dids = db.names_at(at, qualifier->components);
        }
    } else {
        dids = db.names_at(at, {});
    }

    std::vector<CompletionItem> items;
    items.reserve(dids.size());
    for (const hir::DefId did : dids) {
        const hir::Def& def = db.def(did);
        items.push_back(CompletionItem{
            .label = std::string{db.symbol(def.name)},
            .kind = completion_kind(def, db.def_ast_node(did), member),
            .detail = def.holds<hir::DefVariable>()
                          ? db.type_to_string_as_mentioned(def.as<hir::DefVariable>().type_id)
                          : std::string{},
        });
    }
    return items;
}

std::vector<InlayHint> Analysis::inlay_hints(std::string_view path, Range range,
                                             PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return {};
    }
    const hir::FileId fid = maybe_fid.as_id();
    const std::string_view src = db.file_source(fid);
    const size_t end = line_index(fid).offset_of(range.end, enc);
    std::vector<InlayHint> hints;
    std::unordered_set<hir::HirId> seen;
    for (std::optional<size_t> at = find_identifier(
             src, line_index(fid).offset_of(range.start, enc), std::string_view::npos, "var");
         at && *at < end; at = find_identifier(src, *at + 1, std::string_view::npos, "var")) {
        const hir::Span var = span_at(fid, *at, 3);
        const hir::SpanIndexEntry<hir::DefId>* decl = var_decl_at(var);
        // a `var` in a string or comment within a declaration finds the declaration again
        if (!decl || !seen.insert(decl->id.raw()).second) {
            continue;
        }
        const std::optional<std::string> type = explicit_type_at(var);
        const std::optional<Location> name
            = type ? location_of(db.def(decl->id), enc) : std::nullopt;
        if (name) {
            hints.push_back(InlayHint{.position = name->range.end, .label = ": " + *type});
        }
    }

    const size_t start = line_index(fid).offset_of(range.start, enc);
    std::vector<Parens> calls;
    std::vector<Parens> unclosed;
    scan_parens(src, src.size(), calls, unclosed);
    for (const Parens& call : calls) {
        const std::optional<Callee> callee
            = call.open >= start && call.open < end ? callee_at(fid, call.open) : std::nullopt;
        if (!callee) {
            continue;
        }
        const Signature sig = signature_of(db.def_ast_node(callee->did), callee->method);
        size_t arg_start = call.open + 1;
        // a pack's arguments have no one name, so they're left unnamed
        for (size_t i = 0;
             i < sig.names.size() - static_cast<size_t>(sig.pack) && i <= call.commas.size(); ++i) {
            const size_t arg_end
                = skip_whitespace_left(src, i < call.commas.size() ? call.commas[i] : call.close);
            while (arg_start < arg_end && is_whitespace(src[arg_start])) {
                ++arg_start;
            }
            // an argument named like its parameter already says it
            if (arg_start < arg_end && src.substr(arg_start, arg_end - arg_start) != sig.names[i]) {
                hints.push_back(InlayHint{.position = line_index(fid).position_of(arg_start, enc),
                                          .label = sig.names[i] + ": ",
                                          .kind = InlayHintKind::parameter});
            }
            arg_start = i < call.commas.size() ? call.commas[i] + 1 : call.close;
        }
    }
    return hints;
}

std::optional<SignatureHelp> Analysis::signature_help(std::string_view path, Position pos,
                                                      PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return std::nullopt;
    }
    const hir::FileId fid = maybe_fid.as_id();
    std::vector<Parens> closed;
    std::vector<Parens> open;
    scan_parens(db.file_source(fid), line_index(fid).offset_of(pos, enc), closed, open);
    // the innermost call, past any groupings within its arguments
    for (auto it = open.rbegin(); it != open.rend(); ++it) {
        const std::optional<Callee> callee = callee_at(fid, it->open);
        if (!callee) {
            continue;
        }
        Signature sig = signature_of(db.def_ast_node(callee->did), callee->method);
        const std::string* doc = doc_comment_of(db.def(callee->did));
        // a pack takes the rest of the arguments
        const size_t arg
            = sig.pack ? std::min(it->commas.size(), sig.params.size() - 1) : it->commas.size();
        return SignatureHelp{
            .label = std::move(sig.label),
            .documentation = doc ? *doc : std::string{},
            .parameters = std::move(sig.params),
            .active_parameter = static_cast<uint32_t>(arg),
        };
    }
    return std::nullopt;
}

std::vector<Location> Analysis::definition(std::string_view path, Position pos,
                                           PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return {};
    }
    const hir::FileId fid = maybe_fid.as_id();
    if (const auto file = db.imported_file_at(fid, line_index(fid).offset_of(pos, enc))) {
        return {Location{.uri = path_to_uri(file->generic_string()), .range = {}}};
    }
    const std::optional<Resolved> resolved = resolve(fid, pos, enc);
    if (!resolved) {
        return {};
    }

    // one name can resolve in several namespaces at once, list the most specific first
    const ContextDatabase::DefQueryResult& result = resolved->defs;
    std::vector<Location> locations;
    for (const std::optional<hir::Def>* def : {&result.variable, &result.type, &result.mod}) {
        if (!def->has_value()) {
            continue;
        }
        std::optional<Location> loc = location_of(**def, enc);
        if (loc && std::ranges::none_of(locations, [&](const Location& l) {
                return same_start(l, *loc);
            })) {
            locations.push_back(*std::move(loc));
        }
    }
    return locations;
}

std::optional<Hover> Analysis::hover(std::string_view path, Position pos, PositionEncoding enc) {
    const hir::OptId<hir::FileId> maybe_fid = db.file_id_for_path(path);
    if (maybe_fid.empty()) {
        return std::nullopt;
    }
    const hir::FileId fid = maybe_fid.as_id();

    // an `@` builtin, hovered on its name or its `@`
    const std::string_view src = db.file_source(fid);
    size_t at = line_index(fid).offset_of(pos, enc);
    at += static_cast<size_t>(at < src.size() && src[at] == '@');
    if (const std::optional<ScopedIdentifier> ident = scoped_identifier_at(src, at);
        ident && ident->components.size() == 1 && ident->start > 0
        && src[ident->start - 1] == '@') {
        std::optional<std::string> doc = ContextDatabase::builtin_doc("@" + ident->components[0]);
        if (!doc) {
            return std::nullopt;
        }
        return Hover{.contents = *std::move(doc),
                     .range = line_index(fid).range_of(ident->start - 1, ident->len + 1, enc)};
    }

    const std::optional<Resolved> resolved = resolve(fid, pos, enc);
    if (!resolved) {
        return std::nullopt;
    }

    // one section per definition, most specific first: its preview, then its doc comments if any
    const ContextDatabase::DefQueryResult& result = resolved->defs;
    const ContextDatabase::DefIdQueryResult& ids = resolved->ids;
    std::vector<hir::DefId> shown;
    std::string contents;
    for (const auto& [def, maybe_did] :
         {std::pair{&result.variable, ids.variable_id}, std::pair{&result.type, ids.type_id},
          std::pair{&result.mod, ids.mod_id}}) {
        if (!def->has_value() || maybe_did.empty()
            || std::ranges::contains(shown, maybe_did.as_id())) {
            continue;
        }
        const hir::DefId did = maybe_did.as_id();
        shown.push_back(did);
        if (!contents.empty()) {
            contents += "\n\n---\n\n";
        }
        contents += db.pretty_preview_for_def(did, hir::string_preview_mode::ticks_bear);
        if (const std::string* doc = doc_comment_of(**def)) {
            contents += "\n\n";
            contents += *doc;
        }
    }
    // otherwise, the type there (if any) as sema solved it
    static constexpr std::string_view DEPENDS = "depends on compt/generic parameters";
    if (contents.empty()) {
        if (const hir::SpanIndexEntry<hir::DefId>* decl = var_decl_at(resolved->span)) {
            contents = decl->dirty() ? std::string{DEPENDS}
                                     : "`"
                                           + db.type_to_string_as_mentioned(
                                               db.def(decl->id).as<hir::DefVariable>().type_id)
                                           + "`";
        } else if (const hir::SpanIndexEntry<hir::TypeId>* entry = db.type_for_span(resolved->span);
                   entry && resolved->ident.components.front() != "var") {
            contents = entry->dirty() ? std::string{DEPENDS}
                                      : "`" + db.type_to_string_canonical(entry->id) + "`";
        }
    }
    if (contents.empty()) {
        return std::nullopt;
    }
    return Hover{
        .contents = std::move(contents),
        .range = line_index(fid).range_of(resolved->ident.start, resolved->ident.len, enc),
    };
}

const std::string* Analysis::doc_comment_of(const hir::Def& def) {
    // a doc comment documents the line right after it, so look for a block ending on the line
    // before the declaration starts
    const hir::Span span = def.span;
    if (span.is_generated()) {
        return nullptr;
    }
    const uint32_t line
        = line_index(span.file_id).position_of(span.start, PositionEncoding::utf8).line;
    if (line == 0) {
        return nullptr;
    }
    const DocComments& comments = doc_comments(span.file_id);
    const auto it = comments.find(line - 1);
    return it == comments.end() ? nullptr : &it->second;
}

std::optional<Location> Analysis::location_of(hir::Span span, PositionEncoding enc) {
    if (span.is_generated() || db.file_is_intrinsic(span.file_id)) {
        return std::nullopt;
    }
    return Location{
        .uri = path_to_uri(db.file_name(span.file_id)),
        .range = line_index(span.file_id).range_of(span.start, span.len, enc),
    };
}

std::optional<Location> Analysis::location_of(const hir::Def& def, PositionEncoding enc) {
    const hir::Span span = def.span;
    if (span.is_generated() || db.file_is_intrinsic(span.file_id)) {
        return std::nullopt;
    }
    // a def's span can cover its whole declaration, so narrow it to the name when possible
    const std::string_view name = db.symbol(def.name);
    const std::optional<size_t> name_start
        = find_identifier(db.file_source(span.file_id), span.start, span.len, name);
    const size_t start = name_start.value_or(span.start);
    const size_t len = name_start ? name.size() : 0;
    return Location{
        .uri = path_to_uri(db.file_name(span.file_id)),
        .range = line_index(span.file_id).range_of(start, len, enc),
    };
}

} // namespace lsp
