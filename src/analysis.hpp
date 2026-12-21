//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan

#ifndef BEARLS_ANALYSIS_HPP
#define BEARLS_ANALYSIS_HPP

#include "compiler/hir/context_database.hpp"
#include "protocol.hpp"
#include "text.hpp"
#include <compiler/hir/indexing.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lsp {

struct AnalysisOptions {
    /// forwarded to bearc as -I, searched in order
    std::vector<std::string> import_paths;
    /// forwarded to bearc verbatim, e.g. "--warn-cyclic-import"
    std::vector<std::string> extra_args;
};

/// a (possibly scoped) identifier found in source text, e.g. `foo..Bar..baz`
struct ScopedIdentifier {
    /// outermost first, ending with the component the cursor is on
    std::vector<std::string> components;
    /// byte range of the component the cursor is on
    size_t start;
    size_t len;
    /// a member access (`x.field`), whose only component is the member's name
    bool member{false};
};

/// finds the scoped identifier under a byte offset
/// - components right of the cursor are dropped, so the cursor on `Bar` in `foo..Bar..baz` yields
/// {foo, Bar}
/// - a leading `..` (a path from the root scope) is kept as a ".." component, so `..foo..Bar`
/// yields {.., foo, Bar}
/// - member accesses (`x.field`) yield just the member, marked as such
[[nodiscard]] std::optional<ScopedIdentifier> scoped_identifier_at(std::string_view src,
                                                                   size_t offset);

/// `///` doc comment blocks by the (zero-indexed) line they end on, with the markers stripped
/// - a block is a run of consecutive lines that start (after indentation) with `///`, and documents
/// whatever is declared on the line right after it
using DocComments = std::unordered_map<uint32_t, std::string>;

/// finds every doc comment block in a file's source
[[nodiscard]] DocComments scan_doc_comments(std::string_view src);

/// argv for analyzing a single file on its own: `bearc <root> -I <import paths>... <extra args>...`
[[nodiscard]] std::vector<std::string> single_file_args(std::string_view root_path,
                                                        const AnalysisOptions& options);

/// one complete run of bearc's frontend (parsing + sema) rooted at a single file, and the queries
/// the server makes against the result
/// - everything the root transitively imports is analyzed too, and any file with an overlay is
/// read from the overlay instead of from disk
class Analysis {
  public:
    /// args is bearc's argv, starting with "bearc" (which bearc's arg parser skips)
    Analysis(std::vector<std::string> args, std::span<const hir::SourceOverlay> overlays);

    Analysis(const Analysis&) = delete;
    Analysis& operator=(const Analysis&) = delete;

    /// checks whether a file (by canonical path) was part of this analysis
    [[nodiscard]] bool includes_file(std::string_view path) const;

    /// gets the parser and hir diagnostics located in a file
    [[nodiscard]] std::vector<Diagnostic> diagnostics(std::string_view path, PositionEncoding enc);

    /// resolves the identifier at a position to where it's defined
    [[nodiscard]] std::vector<Location> definition(std::string_view path, Position pos,
                                                   PositionEncoding enc);

    /// a preview of whatever the identifier at a position resolves to, followed by its doc
    /// comments (if any), nullopt if it resolves to nothing
    [[nodiscard]] std::optional<Hover> hover(std::string_view path, Position pos,
                                             PositionEncoding enc);

    /// replaces a `var` at a position with the one type it infers
    [[nodiscard]] std::optional<DiagnosticFix>
    explicit_type_fix(std::string_view path, Position pos, PositionEncoding enc);

    /// what can be written where the identifier at a position is being typed: a member after
    /// `.`, a name through the path before `..`, a builtin after `@`, a file or directory in an
    /// import's path, else any name in scope
    [[nodiscard]] std::vector<CompletionItem> completion(std::string_view path, Position pos,
                                                         PositionEncoding enc);

    /// the types `var` declarations in a range infer, shown after their names, and the parameter
    /// each call argument in it is passed as, shown after the argument
    [[nodiscard]] std::vector<InlayHint> inlay_hints(std::string_view path, Range range,
                                                     PositionEncoding enc);

    /// the signature of the innermost call a position is in the arguments of, with the argument
    /// it's on active
    [[nodiscard]] std::optional<SignatureHelp> signature_help(std::string_view path, Position pos,
                                                              PositionEncoding enc);

  private:
    /// the identifier at a position and what it resolves to
    struct Resolved {
        ScopedIdentifier ident;
        hir::Span span;
        ContextDatabase::DefQueryResult defs;
        ContextDatabase::DefIdQueryResult ids;
    };

    [[nodiscard]] std::optional<Resolved> resolve(hir::FileId fid, Position pos,
                                                  PositionEncoding enc);

    /// a function a `(` calls, and whether it's called as a method (so its receiver isn't an
    /// argument)
    struct Callee {
        hir::DefId did;
        bool method;
    };

    /// what continues an import's path, where start is its last component's and dir is what's
    /// before that
    [[nodiscard]] std::vector<CompletionItem> import_completion(hir::FileId fid,
                                                                std::string_view dir, size_t start,
                                                                size_t cursor,
                                                                PositionEncoding enc);

    /// what the `(` at open calls, nullopt if it isn't a call (e.g. a grouping, a builtin, or a
    /// declaration's parameters)
    [[nodiscard]] std::optional<Callee> callee_at(hir::FileId fid, size_t open);

    /// the member a member access or method call names at span, as sema solved it
    [[nodiscard]] hir::OptId<hir::DefId> member_def_at(hir::Span span);

    /// the declaration of the `var` keyword at span, nullptr if span isn't one
    [[nodiscard]] const hir::SpanIndexEntry<hir::DefId>* var_decl_at(hir::Span span);

    /// the type written in place of the `var` keyword at span, nullopt if there's none to write
    [[nodiscard]] std::optional<std::string> explicit_type_at(hir::Span span);

    /// the type of the expression that ends at a `.`, as sema solved it
    [[nodiscard]] hir::OptId<hir::TypeId> owner_type(hir::FileId fid, size_t dot);

    /// a span over a file's source bytes
    [[nodiscard]] hir::Span span_at(hir::FileId fid, size_t start, size_t len);

    /// the span of the identifier at a position, nullopt if there's none
    [[nodiscard]] std::optional<std::pair<ScopedIdentifier, hir::Span>>
    identifier_at(hir::FileId fid, Position pos, PositionEncoding enc);

    /// where a definition's name is, nullopt if it has no real source location
    [[nodiscard]] std::optional<Location> location_of(const hir::Def& def, PositionEncoding enc);

    /// where a span is, nullopt if it has no real source location
    [[nodiscard]] std::optional<Location> location_of(hir::Span span, PositionEncoding enc);

    /// the first diagnostic in did's chain
    [[nodiscard]] hir::DiagnosticId chain_head(hir::DiagnosticId did) const;

    /// the member of head's chain its primary diagnostic is reported at: the outermost "in generic
    /// instantiated here" / "called here" note if there is one (that's where the user's own code
    /// is), else head itself
    [[nodiscard]] hir::DiagnosticId chain_anchor(hir::DiagnosticId head) const;

    /// a note/help that follows another diagnostic in its chain (e.g. "previous definition here"),
    /// which is only reported as part of another diagnostic
    [[nodiscard]] bool is_secondary_in_chain(hir::DiagnosticId did) const;

    /// adds the members of head's chain (except reported_at, where out itself is) to out's related
    /// information, and the edits they suggest to out's fixes
    void add_chain(hir::DiagnosticId head, hir::DiagnosticId reported_at, PositionEncoding enc,
                   Diagnostic& out);

    /// the texts a "remove" / "replace with" diagnostic offers to put in place of its span (a type
    /// can be offered both as mentioned and canonically), empty for any other diagnostic
    [[nodiscard]] std::vector<std::string> fix_texts(hir::DiagnosticId did);
    /// adds one fix per text did offers at loc, titled with did's message when there's only one
    void add_fixes(hir::DiagnosticId did, const Location& loc, const std::string& message,
                   std::vector<DiagnosticFix>& out);
    /// primary message, with the subcode's text (if any) appended in parentheses
    [[nodiscard]] std::string message_for(hir::DiagnosticId did);

    /// lazily built line index over a file's source in db
    [[nodiscard]] const LineIndex& line_index(hir::FileId fid);

    /// the doc comment block right above a definition, nullptr if it has none
    [[nodiscard]] const std::string* doc_comment_of(const hir::Def& def);

    /// lazily scanned doc comments of a file's source in db
    [[nodiscard]] const DocComments& doc_comments(hir::FileId fid);

    [[nodiscard]] Diagnostic diagnostic_for_parser_error(hir::FileId fid, PositionEncoding enc,
                                                         const compiler_error_t& err);

    /// appends what a hir diagnostic is reported as (nothing, if it's only part of its chain's
    /// primary diagnostic) to out
    /// - a chain anchored at an instantiation / call is reported both there and at its head
    void append_diagnostics_for_hir_error(PositionEncoding enc, hir::DiagnosticId did,
                                          std::vector<Diagnostic>& out);

    /// bearc_args keeps pointers into these, so they must be initialized before (and outlive) db
    std::vector<std::string> arg_storage;
    ContextDatabase db;
    /// HirId of a FileId -> index over that file's source (which db owns)
    std::unordered_map<hir::HirId, LineIndex> line_indices;
    /// HirId of a FileId -> doc comments in that file's source
    std::unordered_map<hir::HirId, DocComments> file_doc_comments;
};

} // namespace lsp

#endif // !BEARLS_ANALYSIS_HPP
