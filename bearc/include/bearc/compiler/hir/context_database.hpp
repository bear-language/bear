//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_CONTEXT_DATABASE_HPP
#define COMPILER_HIR_CONTEXT_DATABASE_HPP

#include "cli/args.h"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/diagnostic_hash_map.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "utils/data_arena.hpp"
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

class ContextDatabase {
  public:
    ContextDatabase(int arg_count, const char** args)
        : args{std::make_unique<bearc_args>(parse_cli_args(arg_count, const_cast<char**>(args)))},
          ctx{std::make_unique<hir::Context>(*this->args, hir::Context::instances::multiple,
                                             std::span<hir::SourceOverlay>{})} {}
    ContextDatabase(std::vector<const char*> args_vec)
        : args{std::make_unique<bearc_args>(parse_cli_args(static_cast<int>(args_vec.size()),
                                                           const_cast<char**>(args_vec.data())))},
          ctx{std::make_unique<hir::Context>(*this->args, hir::Context::instances::multiple,
                                             std::span<hir::SourceOverlay>{})} {}
    /// reads any file whose canonical path matches an overlay from that overlay instead of from
    /// disk (e.g. unsaved editor buffers)
    /// - overlays are copied, so they don't need to outlive the database
    /// - the strings pointed to by args_vec still need to outlive the database
    ContextDatabase(std::vector<const char*> args_vec,
                    std::span<const hir::SourceOverlay> overlays);

    struct DefQueryResult {
        std::optional<hir::Def> mod, type, variable;
    };

    struct DefIdQueryResult {
        hir::OptId<hir::DefId> mod_id, type_id, variable_id;
    };

    using Span = hir::Span;

    [[nodiscard]] DefQueryResult
    query_canon_def(const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] DefQueryResult query_def(Span span,
                                           const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] DefQueryResult query_def(hir::ScopeId scope,
                                           const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] DefIdQueryResult
    query_canon_def_id(const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] DefIdQueryResult query_def_id(Span span,
                                                const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] DefIdQueryResult query_def_id(hir::ScopeId scope,
                                                const std::vector<std::string>& canonical_def_name);

    [[nodiscard]] const hir::Exec& exec(hir::ExecId eid) const;

    [[nodiscard]] const hir::Def& def(hir::DefId did) const;

    /// the innermost exec / type / def emplaced at a span containing span, nullptr if there's none
    /// - a dirty entry's id is only one of the values solved there (by compt evals or instances)
    [[nodiscard]] const hir::SpanIndexEntry<hir::ExecId>* exec_for_span(Span span);
    [[nodiscard]] const hir::SpanIndexEntry<hir::TypeId>* type_for_span(Span span);
    [[nodiscard]] const hir::SpanIndexEntry<hir::DefId>* def_for_span(Span span);

    [[nodiscard]] hir::OptId<hir::TypeId> type_of_exec(hir::ExecId eid);

    /// the defs nameable at span, innermost scopes first and shadowed names left out
    /// - with a path (e.g. {"a", "b"} for `a..b..`), only the ones nameable through it
    [[nodiscard]] std::vector<hir::DefId> names_at(Span span, const std::vector<std::string>& path);

    /// the fields and methods `.` reaches at span on a value of tid
    [[nodiscard]] std::vector<hir::DefId> members_at(hir::TypeId tid, Span span);

    [[nodiscard]] const ast_stmt_t* def_ast_node(hir::DefId did) const;

    /// tid, but only mutable at the top level if mut is
    [[nodiscard]] hir::TypeId with_mut(hir::TypeId tid, bool mut);

    [[nodiscard]] int diagnostic_count() const noexcept;

    [[nodiscard]] const hir::Diagnostic& diagnostic(hir::DiagnosticId did) const;

    /// gets the hir (semantic anaylsis phase) / logical diagnostics for a given file
    [[nodiscard]] const llvm::SmallVectorImpl<hir::DiagnosticId>&
    diagnostics_for_file(hir::FileId fid) const;

    /// a file's hir diagnostics, skipping members of chains that are structurally equivalent to a
    /// chain already yielded (e.g. the same error re-emitted by several compt evaluations)
    /// - chains are compared from their heads, so every member of a yielded chain is yielded
    /// - one instance de-duplicates across every pass over it, so iterating it again yields the
    /// same diagnostics
    class UniqueDiagnostics {
      public:
        class iterator {
          public:
            using value_type = hir::DiagnosticId;
            using difference_type = std::ptrdiff_t;

            iterator() = default;

            [[nodiscard]] hir::DiagnosticId operator*() const;
            iterator& operator++();
            iterator operator++(int) {
                iterator prev = *this;
                ++*this;
                return prev;
            }
            [[nodiscard]] bool operator==(std::default_sentinel_t) const;

          private:
            friend UniqueDiagnostics;
            iterator(UniqueDiagnostics& owner, size_t index);
            /// moves index forward to the next diagnostic that should be yielded (if any)
            void settle();

            UniqueDiagnostics* owner{nullptr};
            size_t index{0};
        };

        UniqueDiagnostics(ContextDatabase& db, hir::FileId fid);

        [[nodiscard]] iterator begin() { return iterator{*this, 0}; }
        [[nodiscard]] std::default_sentinel_t end() const noexcept { return {}; }

      private:
        /// whether a diagnostic's chain is yielded (and records it as yielded if so)
        [[nodiscard]] bool should_yield(hir::DiagnosticId did);

        ContextDatabase* db;
        hir::FileId fid;
        /// both are behind pointers so the set's reference to the arena survives a move
        std::unique_ptr<DataArena> arena;
        std::unique_ptr<hir::DiagnosticHashSet> seen_chains;
        /// heads (by id) of the chains that are being yielded
        std::unordered_set<hir::HirId> yielded_heads;
    };

    /// gets the hir diagnostics for a given file, without duplicate chains
    [[nodiscard]] UniqueDiagnostics unique_diagnostics_for_file(hir::FileId fid);

    /// gets the parser diagnostics for a file
    [[nodiscard]] const compiler_error_list_t& parser_diagnostics_for_file(hir::FileId fid) const;

    [[nodiscard]] static std::string message_for_parser_diagnostic(const compiler_error_t& err);

    [[nodiscard]] std::string message_for_diagnostic(hir::DiagnosticId did);

    /// gets the FileId for a canonical file path, if that file was loaded into this database
    [[nodiscard]] hir::OptId<hir::FileId> file_id_for_path(std::string_view path) const;

    /// gets the canonical path of a file
    [[nodiscard]] const char* file_name(hir::FileId fid) const;

    /// gets the full source text that a file was parsed from
    [[nodiscard]] std::string_view file_source(hir::FileId fid) const;

    /// checks if a file is an intrinsic pseudo source file, which has no real path
    [[nodiscard]] bool file_is_intrinsic(hir::FileId fid) const;

    /// gets the string of an interned symbol
    [[nodiscard]] std::string_view symbol(hir::SymbolId sid) const;

    /// gets the string of an interned symbol, through an index into a symbol slice
    [[nodiscard]] std::string_view symbol(hir::IdIdx<hir::SymbolId> sididx) const;

    /// gets a pretty preview for an hir::Def
    /// note: does not have a trailing newline
    [[nodiscard]] std::string pretty_preview_for_def(hir::DefId did,
                                                     hir::string_preview_mode preview_mode
                                                     = hir::string_preview_mode::ticks_bear);

    // make a pretty type string (doesn't exapnd deftypes)
    [[nodiscard]] std::string type_to_string_as_mentioned(hir::TypeId tid);

    // make a pretty type string (expands deftypes)
    [[nodiscard]] std::string type_to_string_canonical(hir::TypeId tid);

    /// a type as mentioned, written to resolve where span is, nullopt if it can't be written there
    [[nodiscard]] std::optional<std::string> type_to_string_at(hir::TypeId tid, Span span);

    /// the directories a file's imports are looked for in, in order
    [[nodiscard]] std::vector<std::filesystem::path> import_dirs_for(hir::FileId importer) const {
        return ctx->import_dirs_for(importer);
    }

    /// the file named by the string literal at an offset into an import, nullopt if there's none
    [[nodiscard]] std::optional<std::filesystem::path> imported_file_at(hir::FileId fid,
                                                                        size_t offset) const {
        return ctx->imported_file_at(fid, offset);
    }

    /// how an `@` builtin (e.g. "@sizeof") is written and what it does, as markdown, nullopt if
    /// there's no such builtin
    [[nodiscard]] static std::optional<std::string> builtin_doc(std::string_view name);
    /// every `@` builtin, e.g. "@sizeof"
    [[nodiscard]] static std::vector<std::string_view> builtin_names();

  private:
    std::unique_ptr<const bearc_args> args;
    /// owned {path, src} copies of the source overlays that ctx reads from
    std::vector<std::pair<std::string, std::string>> overlay_storage;
    std::unique_ptr<hir::Context> ctx;
};

#endif // !COMPILER_HIR_CONTEXT_DATA_BASE_HPP
