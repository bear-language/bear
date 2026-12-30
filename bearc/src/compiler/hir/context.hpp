//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_TABLES_HPP
#define COMPILER_HIR_TABLES_HPP

#include "cli/args.h"
#include "cli/target.h"
#include "compiler/ast/expr.h"
#include "compiler/ast/stmt.h"
#include "compiler/hir/deduction.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/file.hpp"
#include "compiler/hir/generic.hpp"
#include "compiler/hir/id_hash_map.hpp"
#include "compiler/hir/id_set.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/inline_id_map.hpp"
#include "compiler/hir/inline_id_set.hpp"
#include "compiler/hir/layout.hpp"
#include "compiler/hir/node_vector.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/span_index.hpp"
#include "compiler/hir/symbol_hash_map.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/token.h"
#include "utils/data_arena.hpp"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/TargetParser/Triple.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace hir {

/// in-memory contents that replace the on-disk contents of a source file (e.g. an unsaved editor
/// buffer)
/// - path must be the canonical path that the file resolves to (see resolve_on_import_path)
/// - src must be null-terminated and must outlive the Context it is given to
struct SourceOverlay {
    std::string_view path;
    const char* src;
};

struct UndeclaredReportOpts {
    diag_code sub_code = diag_code::not_declared_in_this_scope;
    std::optional<diag_code> code{};
    diag_code suggestion_code = diag_code::did_you_mean_colon;
    OptId<ScopeId> local_scope{};
    bool or_variant_field = false;
    bool search_all_kinds = false;
};

/**
 * primary data container for hir structures
 * - this model allows for IDs and ID slices with no pointers
 */
class Context {
  public:
    /// enum class to initialize Context with additional information that can improve performance
    enum class instances : uint8_t { one, multiple };

    /// constructs a context instance from (cli) flags
    /// - internally set instances to instances::multiple, which means performance will be
    /// unneccesarily worsened if there is only one context instance in your program
    Context(const bearc_args_t& args);

    /// constructs a context instance from (cli) flags
    /// - instances must be set appropriately (instances::one if there is one Context in the
    /// program, else instances::multiple)
    Context(const bearc_args_t& args, instances instances);

    /// constructs a context instance from (cli) flags, reading any file whose canonical path
    /// matches an overlay from that overlay's src instead of from disk
    /// - instances must be set appropriately (instances::one if there is one Context in the
    /// program, else instances::multiple)
    Context(const bearc_args_t& args, instances instances,
            std::span<const SourceOverlay> source_overlays, bool do_register_spans = true);

    /// context is not copy constructable (would be too expensive)
    Context(const Context&) = delete;

    /// context is not copy assignable (would be too expensive)
    Context& operator=(const Context&) = delete;

    /// gets the total diagnostic count for this context, including all errors, warnings, tips
    /// (help), and notes
    int diagnostic_count() const noexcept;
    int error_count() const noexcept;
    int warning_count() const noexcept;
    int note_count() const noexcept;
    int help_count() const noexcept;

    /// indicates whether compact diagnostics are enabled.
    /// - when this is active, diagnostic look "clang-style" instead of the normal "rust-style"
    bool compact_diagnostics_enabled() const noexcept;
    [[nodiscard]] bool is_debug_build() const noexcept { return is_debug_build_; }
    /// checks if this context has any given cli flag enabled
    bool has_flag(cli_flag_e flag) const noexcept;

    // abi related info stuff

    /// gets the register size in bytes for the context
    [[nodiscard]] HirSize register_size_bytes() const noexcept { return register_size_bytes_; }
    /// gets the pointer size in bytes for the context
    [[nodiscard]] HirSize pointer_size_bytes() const noexcept { return pointer_size_bytes_; }
    /// 4 on some 32-bit targets
    [[nodiscard]] HirSize align_of_64_bit_types() const noexcept { return align_of_64_bit_types_; }
    [[nodiscard]] llvm::Triple target() const { return target_triple(args); }

    [[nodiscard]] builtin_type builtin_usize_type() const;

    [[nodiscard]] TypeId usize_type() const;
    [[nodiscard]] builtin_type builtin_isize_type() const;
    [[nodiscard]] ConstantValue usize_value(uint64_t value) const;
    [[nodiscard]] TypeId isize_type() const;

    [[nodiscard]] TypeId type_for_builtin(builtin_type type) const;

    [[nodiscard]] TypeId type_for_var(bool mut = false) const;

    // ----- accessors / emplacers --------

    /// gets the SymbolId for the (string span of) a token
    [[nodiscard]] SymbolId symbol_id(const token_t* tkn);
    /// gets the SymbolId for a string span
    [[nodiscard]] SymbolId symbol_id(const char* start, size_t len);
    /// gets the SymbolId of a string_view
    [[nodiscard]] SymbolId symbol_id(std::string_view sv);
    /// gets the SymbolId for token of tag TOK_IDENTIFIER or of some builtin type like TOK_i32, etc.
    [[nodiscard]] SymbolId symbol_id_for_identifier_tkn(const token_t* tkn);
    /// gets the SymbolId for a given source code Span
    [[nodiscard]] SymbolId symbol_id(Span span);
    /// should be ordered left, right
    [[nodiscard]] SymbolId concat_symbols(SymbolId sid1, SymbolId sid2);
    /// get a symbol, trimming the "" quotes on the outside when interning
    [[nodiscard]] SymbolId symbol_id_for_str_lit_tkn(const token_t* tkn, FileId fid);
    [[nodiscard]] std::string symbol_id_slice_to_string(IdSlice<SymbolId> sid_slice) const;

    /// true on should, else false
    [[nodiscard]] bool should_warn_as_unused(DefId did) const;

    bool try_warn_unnecessarily_declared_mut(DefId did);

    // tries to mark as mutated, always returns the same ExecId that was passed in
    ExecId mark_as_mutated(ExecId eid);

    void do_warn_unused(DefId did);

    /// true on warned, else false
    bool try_warn_unused(DefId did);

    [[nodiscard]] bool is_top_level(DefId did) const;

    [[nodiscard]] bool starts_with_underscore(SymbolId sid) const;

    /// register (or retireve) from a path
    ///
    /// \param path - SymbolId of the interned path string
    [[nodiscard]] FileId file(SymbolId path, bool no_warn = false);
    /// intrinsic file made of a string_literal
    ///
    /// \param name - name, or path, that the intrinsic file
    /// \param string_literal_src - the src
    FileId file_intrinsic(SymbolId name, const char* string_literal_src, bool no_warn = true);

    bool file_is_intrinsic(FileId fid) const;

    bool is_intrinsic(DefId did) const;

    /// registers a file from a given filesystem path
    [[nodiscard]] FileId file(std::filesystem::path& path, bool no_warn = false);
    /// retrieves the file name for a given FileId
    [[nodiscard]] const char* file_name(FileId id) const;
    /// retrieves the FileId for an already registered (canonical) file path, if any
    [[nodiscard]] OptId<FileId> file_id_for_path(std::string_view path) const;
    /// gets the FileAst for a given file
    [[nodiscard]] FileAst& ast(FileId file_id);
    /// gets the FileAst for a given file
    [[nodiscard]] const FileAst& ast(FileId file_id) const;

    // ------ scoping -----------

    /// gets the root scope, i.e. the scope for the top-level namespace, where main() lives (in an
    /// program)
    /// - note: this should only be called when get_or_make_root_scope() has already been called at
    /// least once
    [[nodiscard]] ScopeId root_scope() const;
    /// gets the root scope, i.e. the scope for the top-level namespace, where main() lives (in an
    /// program), and makes the root scope if it doesn't already exist
    [[nodiscard]] ScopeId get_or_make_root_scope();

    /// makes a scope for storing SymbolId -> DefId mappings
    ///
    /// \param parent_scope - optional parent scope for the new scope
    /// \param span - span of this scope, which is recorded to map span -> scope, not the other way
    /// around
    [[nodiscard]] ScopeId make_scope(OptId<ScopeId> parent_scope, Span span);
    /// makes a named scope with a small capacity
    ///
    /// \param parent_scope - optional parent scope for the new scope
    /// \param span - span of this scope, which is recorded to map span -> scope, not the other way
    /// around
    [[nodiscard]] ScopeId make_small_scope(OptId<ScopeId> parent_scope, Span span);
    /// makes a named scope with a medium capacity
    ///
    /// \param parent_scope - optional parent scope for the new scope
    /// \param span - span of this scope, which is recorded to map span -> scope, not the other way
    /// around
    [[nodiscard]] ScopeId make_medium_scope(OptId<ScopeId> parent_scope, Span span);
    /// makes a named scope with a medium capacity
    ///
    /// \param parent_scope - optional parent scope for the new scope
    /// \param span - span of this scope, which is recorded to map span -> scope, not the other way
    /// around
    [[nodiscard]] ScopeId make_scope(OptId<ScopeId> parent_scope, HirSize capacity, Span span);
    [[nodiscard]] ScopeId make_compt_scope(ScopeId parent_scope,
                                           HirSize capacity = Scope::DEFAULT_SMALL_CAP);

    void register_span_to_scope(Span span, ScopeId scope);
    /// finds the scope within the specified span
    [[nodiscard]] ScopeId scope_for_span(Span span);
    /// the innermost indexed exec / type / def containing span, nullptr if there's none
    /// - only indexed when spans are registered
    [[nodiscard]] const SpanIndexEntry<ExecId>* exec_for_span(Span span) {
        return exec_spans.innermost(span);
    }
    [[nodiscard]] const SpanIndexEntry<TypeId>* type_for_span(Span span) {
        return type_spans.innermost(span);
    }
    [[nodiscard]] const SpanIndexEntry<DefId>* def_for_span(Span span) {
        return def_spans.innermost(span);
    }
    /// starts the solve of a def's resolution, returns the one to restore
    /// - spans re-emplaced by a different solve are marked dirty in the span indices
    /// - solves are only tracked when spans are registered
    [[nodiscard]] SpanSolve enter_solve(DefId did);
    /// starts a solve within the current one (e.g. a compt evaluation)
    [[nodiscard]] SpanSolve enter_solve() {
        return register_spans ? std::exchange(solve, SpanSolve{.id = ++solve_cnt,
                                                               .instance = solve.instance,
                                                               .compt = true})
                              : solve;
    }
    void exit_solve(SpanSolve outer) { solve = outer; }

    /// generate a deftype and insert into the provided scoep
    /// - this will forward all references of some identifer to an arbitrary type
    DefId register_generated_deftype(ScopeId scope, SymbolId name, TypeId type_id, DefId parent,
                                     Span span = Span::generated());

    /// allow the Context to clean up the memory footprint of temporary scopes
    /// only to be called when it is certain that there are no living ScopeIds to temporary scopes
    ///
    /// TODO; currently this should not be called since there is no way of marking compt scopes as
    /// needing to remain alive
    bool relinquish_compt_scopes();

    [[nodiscard]] Scope& scope(ScopeId scope);
    [[nodiscard]] OptId<DefId> look_up_variable(ScopeId scope, SymbolId sid) const;
    /// the directories a file's imports are looked for in, in order
    [[nodiscard]] std::vector<std::filesystem::path> import_dirs_for(FileId importer_id) const;
    /// the file named by the string literal at an offset into an import, nullopt if there's none
    [[nodiscard]] std::optional<std::filesystem::path> imported_file_at(FileId fid,
                                                                        size_t offset) const;
    [[nodiscard]] OptId<DefId> look_up_type(ScopeId scope, SymbolId sid) const;
    [[nodiscard]] OptId<DefId> look_up_namespace(ScopeId scope, SymbolId sid) const;
    [[nodiscard]] OptId<DefId> look_up_local_variable(ScopeId scope, SymbolId sid) const;
    [[nodiscard]] OptId<DefId> look_up_local_type(ScopeId scope, SymbolId sid) const;
    [[nodiscard]] OptId<DefId> look_up_local_namespace(ScopeId scope, SymbolId sid) const;

    [[nodiscard]] OptId<DefId> look_up_scoped(auto on_first, auto on_last, ScopeId scope,
                                              IdSlice<SymbolId> id_slice, Span id_span,
                                              DefVisitor* def_visitor = nullptr);

    [[nodiscard]] OptId<DefId>
    look_up_scoped_generic(auto on_first, auto on_last, DefVisitor& def_visitor, ScopeId scope,
                           IdSlice<SymbolId> id_slice, Span id_span,
                           GenericArgIdSliceId gen_args_id,
                           OptId<GenericArgIdSliceId>* maybe_partial_out = nullptr) {
        TickableGenArgSlice targs{gen_arg_id_slice(gen_args_id)};
        const auto maybe_start_scope = scoped_look_up_start(scope, id_slice);
        if (maybe_start_scope.empty()) {
            return {};
        }
        ScopeId curr_scope = maybe_start_scope.as_id();
        for (IdIdx<SymbolId> sidx = id_slice.begin(); sidx != id_slice.end(); sidx++) {
            SymbolId sid = symbol_ids.at(sidx);
            // base case, last elem should be the variable
            if (sidx == id_slice.last_elem()) {
                OptId<DefId> maybe_orig_did = (sidx == id_slice.begin()) ? on_first(curr_scope, sid)
                                                                         : on_last(curr_scope, sid);
                if (maybe_orig_did.empty()) {
                    return {};
                }
                // -- guard infinite instantiation (leads to stack overflow)
                if (++this->generic_inst_depth > MAX_GENERIC_INST_DEPTH) {
                    report_generic_inst_limit(span_for_gen_args(gen_args_id));
                    --this->generic_inst_depth;
                    return {};
                }
                const DefId orig_did = def_visitor.visit_as_dependent(
                    guard_hid(on_first, scope, maybe_orig_did.as_id(), id_slice, id_span));
                // ^^^
                --this->generic_inst_depth;
                return try_instantiate_def_on_scoped_lookup_if_needed(def_visitor, targs, orig_did,
                                                                      true, // last
                                                                      maybe_partial_out);
            }
            if (auto maybe_mod = (sidx == id_slice.begin())
                                     ? look_up_namespace(curr_scope, sid)
                                     : look_up_local_namespace(curr_scope, sid);
                maybe_mod.has_value()) {
                curr_scope = def(guard_hid_namespace(
                                     scope, maybe_mod.as_id(),
                                     IdSlice<SymbolId>{id_slice.begin(),
                                                       sidx.raw() + 1 - id_slice.begin().raw()},
                                     id_span))
                                 .as<DefModule>()
                                 .scope;
            } else if (OptId<DefId> maybe_type = (sidx == id_slice.begin())
                                                     ? look_up_type(curr_scope, sid)
                                                     : look_up_local_type(curr_scope, sid);
                       maybe_type.has_value()) {
                DefId orig_did = guard_hid_type(
                    scope, maybe_type.as_id(),
                    IdSlice<SymbolId>{id_slice.begin(), sidx.raw() + 1 - id_slice.begin().raw()},
                    id_span);

                OptId<DefId> maybe_instance_did = try_instantiate_def_on_scoped_lookup_if_needed(
                    def_visitor, targs, orig_did, false); // not last
                if (maybe_instance_did.empty()) {
                    return {};
                }
                curr_scope = scope_for_def(maybe_instance_did.as_id());
            } else {
                return {}; // not found
            }
        }
        // never entered the loop, so not found
        return OptId<DefId>{};
    }

    [[nodiscard]] OptId<DefId> look_up_scoped_type_generic(DefVisitor& def_visitor, ScopeId scope,
                                                           IdSlice<SymbolId> id_slice, Span id_span,
                                                           GenericArgIdSliceId gen_args_id) {
        return look_up_scoped_generic(
            [this](ScopeId scope, SymbolId sid) { return look_up_type(scope, sid); },
            [this](ScopeId scope, SymbolId sid) { return look_up_local_type(scope, sid); },
            def_visitor, scope, id_slice, id_span, gen_args_id);
    }

    [[nodiscard]] OptId<DefId> look_up_scoped_variable_generic(
        DefVisitor& def_visitor, ScopeId scope, IdSlice<SymbolId> id_slice, Span id_span,
        GenericArgIdSliceId gen_args_id, OptId<GenericArgIdSliceId>* maybe_partial_out = nullptr) {
        return look_up_scoped_generic(
            [this](ScopeId scope, SymbolId sid) { return look_up_variable(scope, sid); },
            [this](ScopeId scope, SymbolId sid) { return look_up_local_variable(scope, sid); },
            def_visitor, scope, id_slice, id_span, gen_args_id, maybe_partial_out);
    }

    [[nodiscard]] OptId<DefId> look_up_scoped_namespace_generic(DefVisitor& def_visitor,
                                                                ScopeId scope,
                                                                IdSlice<SymbolId> id_slice,
                                                                Span id_span,
                                                                GenericArgIdSliceId gen_args_id) {
        return look_up_scoped_generic(
            [this](ScopeId scope, SymbolId sid) { return look_up_namespace(scope, sid); },
            [this](ScopeId scope, SymbolId sid) { return look_up_local_namespace(scope, sid); },
            def_visitor, scope, id_slice, id_span, gen_args_id);
    }
    /// finds a variable and attempts to resolve definitions on the way to it
    [[nodiscard]] OptId<DefId> look_up_scoped_variable(ScopeId scope, IdSlice<SymbolId> id_slice,
                                                       Span id_span,
                                                       DefVisitor* def_visitor = nullptr);
    /// finds a type and attempts to resolve definitions on the way to it
    [[nodiscard]] OptId<DefId> look_up_scoped_type(ScopeId scope, IdSlice<SymbolId> id_slice,
                                                   Span id_span, DefVisitor* def_visitor = nullptr);
    [[nodiscard]] OptId<DefId> look_up_scoped_namespace(ScopeId scope, IdSlice<SymbolId> id_slice,
                                                        Span id_span);
    [[nodiscard]] OptId<ScopeId> scoped_look_up_start(ScopeId scope, IdSlice<SymbolId>& id_slice) {
        if (id_slice.len() <= 1) {
            return scope;
        }
        const SymbolId first = symbol_ids.at(id_slice.begin());
        if (first == symbol_id<"..">()) {
            id_slice = id_slice.sub_slice(1, id_slice.len());
            return root_scope();
        }
        for (size_t i = 0; i < BUILTIN_TYPE_COUNT; ++i) {
            if (first == builtin_sids[i]) {
                id_slice = id_slice.sub_slice(1, id_slice.len());
                return canon_tid_to_method_scope.at(type(builtin_tids[i]).canonical);
            }
        }
        return scope;
    }
    DefId guard_hid(auto F, ScopeId scope, DefId did, IdSlice<SymbolId> id_slice, Span id_span) {
        const Def& defin = this->def(did);
        if (defin.pub) {
            return did;
        }

        const OptId<DefId> maybe_locally_availible = F(scope, defin.name);
        if (!maybe_locally_availible.has_value() || maybe_locally_availible.as_id() != did) {
            auto d0 = emplace_diagnostic_with_message_value(
                id_span, diag_code::is_declared_hid, diag_type::error,
                DiagnosticIdentifierBeforeMessage{.sid_slice = id_slice});

            auto d1 = emplace_diagnostic_with_message_value(
                defin.span, diag_code::declared_here, diag_type::note,
                DiagnosticIdentifierBeforeMessage{.sid_slice = id_slice});

            link_diagnostic(d0, d1);
        }
        return did;
    }
    [[nodiscard]] DefId guard_hid_type(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice,
                                       Span id_span);
    [[nodiscard]] DefId guard_hid_variable(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice,
                                           Span id_span);
    [[nodiscard]] DefId guard_hid_namespace(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice,
                                            Span id_span);

    [[nodiscard]] OptId<DefId> look_up_scoped_bypassing_visibility(auto on_first, auto on_last,
                                                                   ScopeId scope,
                                                                   IdSlice<SymbolId> id_slice);

    [[nodiscard]] OptId<DefId>
    look_up_scoped_variable_bypassing_visibility(ScopeId scope, IdSlice<SymbolId> id_slice);
    [[nodiscard]] OptId<DefId> look_up_scoped_type_bypassing_visibility(ScopeId scope,
                                                                        IdSlice<SymbolId> id_slice);

    [[nodiscard]] OptId<DefId>
    look_up_scoped_namespace_bypassing_visibility(ScopeId scope, IdSlice<SymbolId> id_slice);

    [[nodiscard]] bool scope_has_parent(ScopeId local_scope, ScopeId possible_parent) const;

    /// simply looks up a local variable inside some scope and issues a diagnostic if necessary
    /// struct_def must correspond to a Def with value of DefStruct
    /// only returns a DefId if it is a variable definition
    [[nodiscard]] OptId<DefId>
    look_up_member_var_guarding_hid(DefId struct_did, SymbolId symbol_id, Span id_span,
                                    ScopeId local_scope,
                                    std::optional<std::reference_wrapper<DiagLinker>> dl = {});

    /// tries to get a valid struct member index given a compt exec; emits diagnostics on failure
    [[nodiscard]] std::optional<HirSize> try_member_index(DefId struct_did, ExecId ord_eid);
    /// diagnoses an index past the struct's members
    [[nodiscard]] std::optional<HirSize> guard_member_index(DefId struct_did, uint64_t idx,
                                                            Span span);

    /// returns some only when a DefFunction or DefGenericFunction is found
    [[nodiscard]] OptId<DefId>
    look_up_member_function_guarding_hid(DefVisitor& def_visitor, DefId struct_did,
                                         SymbolId symbol_id, Span id_span, ScopeId local_scope);

    [[nodiscard]] OptId<DefId> look_up_generic_member_function_guarding_hid(
        DefVisitor& def_visitor, const Def& struct_def, SymbolId symbol_id, Span id_span,
        ScopeId local_scope, GenericArgIdSliceId gen_args,
        OptId<GenericArgIdSliceId>* maybe_partial_out = nullptr);

    [[nodiscard]] OptId<DefId> look_up_member_function_no_diag_except_hid(const Def& struct_def,
                                                                          SymbolId symbol_id,
                                                                          Span id_span,
                                                                          ScopeId local_scope);

    [[nodiscard]] OptId<DefId> look_up_member_var_no_diag_except_hid(const Def& struct_def,
                                                                     SymbolId symbol_id,
                                                                     Span id_span,
                                                                     ScopeId local_scope);

    [[nodiscard]] bool defined_bypassing_visibility(ScopeId scope, IdSlice<SymbolId> id_slice);

    /// checks if a provided SymbolId slice correpsonds to an existent value or defintion
    /// scope - the scope within which to search for the definition
    /// id_slice - the identifer to search for
    /// id_span - span corresponding to the used ID for diagnostic purposes
    /// member - true: identifer is a structured member (e.g. `foo.bar.a`); false: identifer is a
    /// scope identifier (e.g. `foo..Foo..Bar`)
    [[nodiscard]] bool defined(ScopeId scope, IdSlice<SymbolId> id_slice, Span id_span,
                               bool member);

    /// finds the scope containing a definition
    /// TODO: make this work for non-top-level defs
    [[nodiscard]] ScopeId containing_scope(DefId did) const;

    void register_func_to_scope(DefId did, ScopeId scope_id);

    [[nodiscard]] OptId<ScopeId> func_to_scope(DefId did);

    [[nodiscard]] Span name_span_for_def(DefId did) const;

    /// did should correspand to DefFunction or DefFunctionPrototype
    /// - on failure, returns Span::generated()
    [[nodiscard]] Span function_header_span_for_def(DefId did) const;

    /// record ordered definitions to be frozen as an IdSlice<DefId> corresponding to a DefId
    /// (particularly requiring ordered members, like a struct)
    void register_ordered_defs(DefId def, llvm::SmallVectorImpl<DefId>& vec);
    /// record static definitions to be frozen as an IdSlice<DefId> corresponding to a DefId
    /// (particularly requiring ordered members, like a struct)
    void register_static_defs(DefId def, llvm::SmallVectorImpl<DefId>& vec);

    /// gets the ordered def for a structure's DefId
    [[nodiscard]] IdSlice<DefId> ordered_defs_for(DefId def);
    /// gets the static defs for a structure's DefId
    [[nodiscard]] IdSlice<DefId> static_defs_for(DefId def);
    /// indicates resolution state of a definition
    [[nodiscard]] Def::resol_state resol_state_of(DefId def) const;
    void set_resol_state_of(DefId def, Def::resol_state resol_state);

    [[nodiscard]] Def::mention_state mention_state_of(DefId def) const;
    // will promote unmentioned to mentioned and mentioned to mutated, but never backwards
    void promote_mention_state_of(DefId def, Def::mention_state mention_state);
    IdSlice<SymbolId> symbol_slice(token_ptr_slice_t token_slice);

    // diagnostics
    void handle_bump_diag_counts(diag_code code, diag_type type);
    DiagnosticId emplace_diagnostic(Span span, diag_code code, diag_type type,
                                    OptId<DiagnosticId> next = OptId<DiagnosticId>{});
    DiagnosticId emplace_diagnostic(Span span, diag_code code, diag_type type,
                                    DiagnosticInfoValue value,
                                    OptId<DiagnosticId> next = OptId<DiagnosticId>{});
    DiagnosticId emplace_diagnostic(Span span, diag_code code, diag_type type,
                                    DiagnosticMessageValue message_value, DiagnosticInfoValue value,
                                    OptId<DiagnosticId> next = OptId<DiagnosticId>{});
    DiagnosticId emplace_diagnostic_with_message_value(Span span, diag_code code, diag_type type,
                                                       DiagnosticMessageValue message_value,
                                                       OptId<DiagnosticId> next
                                                       = OptId<DiagnosticId>{});
    /// an error whose text is all from the user's source, e.g. a `requires` clause's message
    DiagnosticId emplace_custom_error(Span span, SymbolId msg,
                                      DiagnosticInfoValue info = DiagnosticNoOtherInfo{});
    void link_diagnostic(DiagnosticId diag, DiagnosticId next);

    // only use when this diagnostic is known to follow another diagnostic but the previous
    // diagnostic's id is unavailable
    void force_link_diagnostic(DiagnosticId diag);

    /// can be nullptr if there is no previous diagnostic
    [[nodiscard]] Diagnostic* prev_diagnostic();

    [[nodiscard]] DiagnosticId diagnostics_end_id() const { return diagnostics.end_id(); }

    void print_diagnostics_from(DiagnosticId start);

    // try to chain custom diagnostics in a pretty way (link them only with each other)
    void print_diagnostic(DiagnosticId diag, bool print_file = true, bool force_print = false);
    void force_print_diagnostic(DiagnosticId diag, bool print_file = true) {
        print_diagnostic(diag, print_file, true);
    }

    // check if the most recent diagnostic chain contains a particular code
    [[nodiscard]] bool last_diagnostic_chain_contains(diag_code code);

    // type emplacer
    /// emplaces and gets the id from a new CanonicalTypeId c
    /// orresponding to a TypeId which points
    /// to the first structural representation of the canonical type
    [[nodiscard]] CanonicalTypeId
    emplace_and_get_canonical_type_id(TypeId first_structural_type_id);

    [[nodiscard]] CanonicalGenericArgsId
    emplace_and_get_canonical_gen_args_slice_id(GenericArgIdSliceId first_structural_slice_id);

    [[nodiscard]] GenericArgIdSliceId
    get_arg_id_for_canonical_arg_id(CanonicalGenericArgsId canon_id);

    /// emplaces a type, setting its CanonicalTypeId, and returning its TypeId
    [[nodiscard]] TypeId emplace_type(const TypeValue& value, Span span, bool mut);
    [[nodiscard]] TypeId with_mut(TypeId tid, bool mut);
    /// a reference to a reference (e.g. thru a deftype) collapses into one, `mut` only if both are
    [[nodiscard]] TypeId emplace_ref(TypeId inner, bool mut, Span span);
    [[nodiscard]] bool ref_is_mut(const Type& ref_ty) const;
    [[nodiscard]] TypeId with_written_mut(TypeId inferred_tid, TypeId written_tid);

    /// accessfor for a def thru a DefId
    [[nodiscard]] Def& def(DefId def_id);

    /// get the canonical name of a definition
    [[nodiscard]] IdSlice<SymbolId> canonical_name(DefId def_id);

    /// trys to access a direct function def or a compt function ptr
    /// basically, if a value is a know compt variable pointing to some known function, we will get
    /// that function's defintion instead of the defintion of the compt variable (of a function
    /// pointer type)
    const Def& try_func_def(DefId def_id);
    DefId try_func_did(DefId def_id);
    FileId def_to_file_id(DefId def) const;
    Span make_def_name_span(DefId def, const ast_stmt_t* stmt) const;
    Span make_top_level_def_name_span(DefId def) const;

    bool is_top_level_def_with_associated_scope(DefId def_id) const;
    /// gets the named scope for a top level def. fails if a scope cannot be found
    /// - note: NOT the containing scope for a given def.
    [[nodiscard]] ScopeId scope_for_def(DefId def) const;
    /// trys to look up the scope for a top level def, like a struct's scope or a function's scope
    /// - note: NOT the containing scope for a given def.
    [[nodiscard]] OptId<ScopeId> try_scope_for_def(DefId def) const;

    /// for registering definitions at the top level before resolution
    DefId register_top_level_def(SymbolId name, bool pub, bool compt, bool statik, bool generic,
                                 Span span, const ast_stmt_t* stmt,
                                 OptId<DefId> parent = OptId<DefId>{});
    DefId register_top_level_def(SymbolId name, bool pub, bool compt, bool statik, bool generic,
                                 Span span, const ast_stmt_t* stmt, OptId<DefId> parent,
                                 uint8_t align_pref, abi_lang abi = abi_lang::bear);

    DefId register_compt_def(SymbolId name, Span span, OptId<DefId> parent,
                             DefValue value = DefUnevaluated{}, const ast_stmt_t* stmt = nullptr);

    DefId register_def(SymbolId name, Span span, OptId<DefId> parent,
                       DefValue value = DefUnevaluated{}, const ast_stmt_t* stmt = nullptr);

    DefId register_def(SymbolId name, bool compt, bool statik, uint8_t align_pref, Span span,
                       const ast_stmt_t* stmt, DefValue value,
                       OptId<DefId> parent = OptId<DefId>{});

    void insert_variable(ScopeId scope_id, SymbolId sid, DefId did);
    void insert_type(ScopeId scope_id, SymbolId sid, DefId did);

    // should only be used for types
    [[nodiscard]] IdHashMap<DefId, ScopeId>& defs_to_scopes();

    template <typename... Args> [[nodiscard]] ExecId register_exec(Args&&... args) {
        return execs.emplace_and_get_id(std::forward<Args>(args)...);
    }
    [[nodiscard]] ExecId emplace_exec(const ExecValue& value, Span span,
                                      bool should_be_compt = false);

    [[nodiscard]] ExecId emplace_compt_exec(const ExecValue& value, Span span);

    /// reserves a non-compt ExecId whose value is filled in later with set_reserved_exec_value
    ///
    /// - WARNING: only use this when an exec must be referenced before its value can be built
    /// (e.g. a loop block targeted by break/continue jumps emitted while solving its body)
    /// - WARNING: never use this for compt execs which need pure identities
    /// - WARNING: only use this when the exec's lifetime is obvious and will not be inspected
    [[nodiscard]] ExecId reserve_exec(Span span);

    /// fills in an exec reserved with reserve_exec, see reserve_exec for the WARNINGs
    ///
    /// - WARNING: must be called exactly once per reserved exec and never on any other exec
    void set_reserved_exec_value(ExecId eid, const ExecValue& value);
    void replace_exec_value(ExecId eid, const ExecValue& value);

    [[nodiscard]] GenericArgId emplace_generic_arg(GenericArgValue value);

    [[nodiscard]] GenericArgIdSliceId emplace_generic_arg_id_slice(IdSlice<GenericArgId> value);

    [[nodiscard]] GenericParamId emplace_generic_param(Span span, GenericParamValue value,
                                                       SymbolId name);

    void set_gen_param_default(GenericParamId pid, GenericArgId aid) {
        gen_param_defaults.insert(pid, aid);
    }
    [[nodiscard]] OptId<GenericArgId> gen_param_default(GenericParamId pid) const {
        return gen_param_defaults.at(pid);
    }

    /// args plus defaults for the params left off, none if one has no default
    [[nodiscard]] OptId<GenericArgIdSliceId> try_with_default_gen_args(DefVisitor& def_visitor,
                                                                       DefId did,
                                                                       IdSlice<GenericArgId> args,
                                                                       Span span);
    /// nullopt if a param has no default, empty if instantiating failed
    [[nodiscard]] std::optional<OptId<DefId>> try_all_defaults_instance(DefVisitor& def_visitor,
                                                                        DefId did, Span span);
    /// leading params without defaults
    [[nodiscard]] HirSize num_required_gen_params(IdSlice<GenericParamId> params) const;

    // ----- info viewing ------

    /// get the c-string corresponding to a SymbolId
    /// - this is guranteed to be null-terminated
    [[nodiscard]] const char* symbol_id_to_cstr(SymbolId id) const;

    // gets the std::string_view associated with a SymbolId
    /// - this is guranteed to be null-terminated
    [[nodiscard]] std::string_view symbol(SymbolId id) const;

    // ------ transformers -----
    void explore_imports(FileId root_id);
    void explore_imports(FileId importer_file_id, llvm::SmallVectorImpl<FileId>& import_stack,
                         const ast_expr_t* import_path);
    /// prints info based on cli-flags
    void try_print_info();

    void print_diagnostics_summary();

    // converters
    [[nodiscard]] SymbolId symbol_id(IdIdx<SymbolId> sididx) const;
    template <StringLiteral S> [[nodiscard]] SymbolId symbol_id() {
        // when there's only one instance for the life of the program, we can safely cache the
        // symbol_id in static memory for a given string literal as such:
        if (only_one_context_instance) {
            static const SymbolId sid = symbol_id(S.get()); // cache result
            return sid;
        }
        // otherwise, we much compute it for the current context
        return symbol_id(S.get());
    }
    [[nodiscard]] FileId file_id(IdIdx<FileId> ididx) const;
    /// gets the canonical type value (bypassing deftypes)
    [[nodiscard]] const Type& type(IdIdx<TypeId> ididx) const;
    /// gets the canonical type value (bypassing deftypes)
    [[nodiscard]] Type& type(IdIdx<TypeId> ididx);
    /// gets the canonical type value (bypassing deftypes)
    [[nodiscard]] const Type& type(TypeId id) const;
    /// gets the canonical type value (bypassing deftypes)
    [[nodiscard]] Type& type(TypeId id);

    // gets inner tid if tid corresponds to a TypeRef, this also bypasses deftypes
    [[nodiscard]] TypeId try_decay(TypeId tid) const;

    DiagnosticId do_todo_diagnostic(Span span, OptId<SymbolId> maybe_sid, diag_type type);

    /// gets the type value without bypassing deftypes
    [[nodiscard]] const Type& type_as_mentioned(IdIdx<TypeId> ididx) const;
    /// gets the type value without bypassing deftypes
    [[nodiscard]] Type& type_as_mentioned(IdIdx<TypeId> ididx);
    /// gets the type value without bypassing deftypes
    [[nodiscard]] const Type& type_as_mentioned(TypeId id) const;
    /// gets the type value without bypassing deftypes
    [[nodiscard]] Type& type_as_mentioned(TypeId id);

    [[nodiscard]] TypeId type_id(IdIdx<TypeId> tid) const;

    /// checks if two types are exactly equivalent
    [[nodiscard]] bool equivalent_type(TypeId tid1, TypeId tid2) const;

    /// assignable type, like when it comes to assigning one value to another
    /// - types should be explicit
    [[nodiscard]] bool assignable_from_type_to(TypeId from, TypeId to);

    /// assignable type, like when it comes to assigning one value to another
    /// - types may be implicit (contain `var`)
    [[nodiscard]] bool assignable_and_inferable_from_type_to(TypeId from, TypeId to);

    /// checks if two types are equivalent, ignoring mut qualifiers
    /// note: this is a lot slower than equivalent_type(TypeId,TypeId))
    [[nodiscard]] bool equivalent_type_ignoring_mut(TypeId tid1, TypeId tid2);

    [[nodiscard]] bool type_inferable_as(TypeId tid1, TypeId tid2);

    [[nodiscard]] bool equivalent_type_slice(IdSlice<TypeId> s1, IdSlice<TypeId> s2) const;

    [[nodiscard]] bool type_castable_to(TypeId from, TypeId to) const;
    [[nodiscard]] bool is_str_type(TypeId tid) const;
    [[nodiscard]] bool is_byte_slice_type(TypeId tid, bool allow_mut) const;

    /// whether a decl written as `var` takes on `inferred_tid` as is, because it's a reference
    [[nodiscard]] bool var_binds_ref(TypeId written_tid, TypeId inferred_tid) const;

    [[nodiscard]] TypeId var_type_for_init(TypeId written_tid, const ast_expr_t* rhs);

    /// returns true on mismatch, else false
    /// - emplaces appropriate diagnostics, including help messages
    bool guard_non_assignable_inferred_type(TypeId from, TypeId to, Span from_span);

    /// top-level `mut` on a by-value param only makes the binding mutable (like on struct
    /// members), so contracts ignore it
    [[nodiscard]] TypeId without_binding_mut(TypeId param_tid);
    [[nodiscard]] OptId<DefId> try_associated_type(TypeId tid) const;
    /// a `mt` receiver satisfies a contract's `mt mut` one, since it asks less of callers
    [[nodiscard]] bool receiver_satisfies_contract(TypeId ct_tid, TypeId fn_tid, TypeId self_tid);
    [[nodiscard]] bool compatible_contract_params(IdSlice<TypeId> s1, IdSlice<TypeId> s2,
                                                  TypeId self_tid, bool takes_self);

    // returns true on an invalid return type
    bool report_invalid_return_type(OptId<TypeId>& maybe_return_tid, bool is_compt);
    /// whether `tid` is or holds a variant, not thru a pointer; `via` is set to the member with it
    [[nodiscard]] bool holds_variant_by_value(DefVisitor& def_visitor, TypeId tid,
                                              OptId<DefId>& via);
    void report_if_invalid_in_c_abi(DefVisitor& def_visitor, DefId fn_did, TypeId tid);
    void report_if_compt_needs_drop(DefId did, TypeId tid);

    DiagRange report_invalid_contract(DefId did, IdSlice<SymbolId> contract_sid,
                                      Span contract_mention_span);

    DiagRange report_deftype_to_mut_type(TypeId tid);

    DiagRange report_use_of_undeclared(ScopeId scope, scope_kind scope_kind,
                                       IdSlice<SymbolId> sid_slice, Span id_span,
                                       UndeclaredReportOpts opts = {});

    DiagRange report_use_of_undeclared(ScopeId scope, scope_kind scope_kind, SymbolId sid,
                                       Span id_span, UndeclaredReportOpts opts = {});

    /// returns HIR_SIZE_MAX when max_acceptable is exceeded
    [[nodiscard]] HirSize levenshtein_distance(SymbolId sid1, SymbolId sid2,
                                               HirSize max_acceptable);

    struct PathWalk {
        ScopeId base;
        OptId<DefId> base_did;
        HirSize resolved;
        OptId<DefId> last_did;
        scope_kind last_kind;
    };

    [[nodiscard]] std::optional<PathWalk>
    walk_path_quietly(ScopeId start, llvm::ArrayRef<SymbolId> path,
                      llvm::ArrayRef<scope_kind> leaf_kinds) const;

    [[nodiscard]] std::pair<OptId<SymbolId>, OptId<DefId>>
    best_match_for_undeclared_symbol(const PathWalk& walk, llvm::ArrayRef<scope_kind> kinds,
                                     IdSlice<SymbolId> sid_slice, Span id_span, bool local_only,
                                     llvm::function_ref<bool(SymbolId)> accept);

    [[nodiscard]] const Def& def(DefId id) const { return defs.at(id); }

    [[nodiscard]] const Def& def(IdIdx<DefId> id) const { return defs.at(def_ids.at(id)); }

    [[nodiscard]] Def& def(IdIdx<DefId> id) { return defs.at(def_ids.at(id)); }

    /// try to get a struct DefId, bypassing deftypes
    [[nodiscard]] OptId<DefId> ensure_struct_def(DefId did) const;

    [[nodiscard]] OptId<DefId> ensure_struct_or_generic_struct_def(DefId did) const;

    /// try to get a union DefId, bypassing deftypes
    [[nodiscard]] OptId<DefId> ensure_union_def(DefId did) const;

    /// try to get a variant DefId, bypassing deftypes
    [[nodiscard]] OptId<DefId> ensure_variant_def(DefId did) const;

    [[nodiscard]] DefId def_id(IdIdx<DefId> id) const;

    [[nodiscard]] const Exec& exec(ExecId id) const;

    [[nodiscard]] const Exec& exec(IdIdx<ExecId> id) const;

    [[nodiscard]] const Diagnostic& diagnostic(DiagnosticId did) const;

    [[nodiscard]] BlockId emplace_block(Block block);

    [[nodiscard]] const Block& block(BlockId bid) const;

    [[nodiscard]] GenericArg gen_arg(GenericArgId id) const;

    [[nodiscard]] GenericArg gen_arg(IdIdx<GenericArgId> id) const;

    [[nodiscard]] GenericArgId gen_arg_id(IdIdx<GenericArgId> id) const;

    [[nodiscard]] GenericParam gen_param(GenericParamId id) const;

    [[nodiscard]] GenericParam gen_param(IdIdx<GenericParamId> id) const;

    [[nodiscard]] GenericParamId gen_param_id(IdIdx<GenericParamId> id) const;

    [[nodiscard]] IdSlice<GenericArgId> gen_arg_id_slice(GenericArgIdSliceId id) const;

    [[nodiscard]] OptId<DefId> try_def_id_for_type_id(TypeId tid) const;

    [[nodiscard]] ExecId exec_id(IdIdx<ExecId> id) const;

    [[nodiscard]] IdSlice<ExecId> exec_id_slice(ExecIdSliceId id) const;

    [[nodiscard]] ExecIdSliceId emplace_exec_id_slice(IdSlice<ExecId> slice);

    [[nodiscard]] Layout layout(LayoutId id) const;

    [[nodiscard]] LayoutId layout_id(IdIdx<LayoutId> id) const;

    [[nodiscard]] LayoutId emplace_layout(Layout lay);

    [[nodiscard]] const Scope& scope(ScopeId sid) const;

    [[nodiscard]] const MoveMap& move_map(MoveMapId mid) const;
    [[nodiscard]] MoveMap& move_map(MoveMapId mid);

    /// makes a move map from a specified arena
    /// - note: make sure that the returned MoveMapId does not escape the liftime of the arena
    /// passed in here, since the move map will become junk once the arena is destructed
    [[nodiscard]] MoveMapId make_move_map(OptId<MoveMapId> parent, DataArena& arena);

    /// makes a move map that persists by using arena storage from inside of context
    /// - use this for the top-level move_map within functions
    [[nodiscard]] MoveMapId make_persistent_move_map(OptId<MoveMapId> parent = {});

    /// checks for an exec that moves this def for the provided move map, or a parent of it
    [[nodiscard]] MoveResult moved(MoveMapId mid, DefId did) const;

    /// checks for an exec that moves this def for a parent of the provided move map
    [[nodiscard]] MoveResult already_moved(MoveMapId mid, DefId did) const;

    [[nodiscard]] const ast_stmt_t* def_ast_node(DefId def_id) const;

    /// tries to get an expr for a function (if it an expr-func)
    ///
    /// - returns nullptr if no such expr exists
    [[nodiscard]] const ast_expr_t* try_expr_for_func(DefId def_id) const;

    /// used primarily for register closure bodies to their anonymous def
    void insert_expr_for_def(DefId did, const ast_expr_t* expr);

    [[nodiscard]] bool is_struct_def(DefId def_id) const;
    [[nodiscard]] bool is_contract_impl_def(DefId def_id) const;
    [[nodiscard]] bool is_variant_def(DefId def_id) const;

    [[nodiscard]] bool is_union_def(DefId def_id) const;

    [[nodiscard]] DefId begin_def_id() const;

    [[nodiscard]] DefId end_def_id() const;

    [[nodiscard]] Offset offset(IdIdx<Offset> offset_idx) const;

    /// checks if a Def is a struct without resolving it
    [[nodiscard]] bool is_struct(DefId did) const;
    /// checks if a Def is a union without resolving it
    [[nodiscard]] bool is_union(DefId did) const;
    /// checks if a Def is a variant without resolving it
    [[nodiscard]] bool is_variant(DefId did) const;
    /// checks if a Def is a variant field without resolving it
    [[nodiscard]] bool is_variant_field(DefId did) const;

    [[nodiscard]] bool is_contract(DefId did) const;

    [[nodiscard]] bool is_function(DefId did) const;

    /// try to go from Foo to Bar..Foo
    [[nodiscard]] IdSlice<SymbolId> try_singly_qualified_name(DefId did);

    [[nodiscard]] bool def_id_slice_contains_def_id(IdSlice<DefId> def_id_slice,
                                                    DefId def_id) const;

    /// emplaces diagnostics as appropriate
    /// - returns false on issue
    [[nodiscard]] bool check_variant_field_has_parent(DiagLinker& dl, DefId variant_field_did,
                                                      DefId variant_did, Span id_span);

    /// checks if a type can be inferred as another
    /// - ordering of the arguments doesn't matter
    [[nodiscard]] bool inferable_as_self(TypeId tid1, TypeId tid2, TypeId self_tid);

    /// checks if two functions signatures match
    /// returns true on match, else false (also returns false if either DefId does not correspond to
    /// a function)
    [[nodiscard]] bool func_sigs_match_for_contract(DefId did1, DefId did2, TypeId self_tid);

    /// does nothing if either passed in DefId isn't a DefFunction or DefFunctionPrototype
    /// - emplaces notes and assumes that an initial primary error has already been emplaced
    /// - returns the first DiagnosticId (to be linked) if it exists
    DiagRange report_function_disagreement_with_contract(DefId contract_fn_proto_did,
                                                         DefId function_did, TypeId self_tid);

    /// tries to get the default (compt) value for a variable definition of some type
    /// - emits diagnostics when a default value is not found
    ///
    /// return some (compt) ExecId if a value is found, else returns none
    ///
    /// - tid - the type
    /// - compt - indicates whether this should be fully solved at compt
    [[nodiscard]] OptId<ExecId> try_default_value_for_type(TypeId tid, Span span,
                                                           bool compt = true);

    [[nodiscard]] ExecId default_value_for_builtin_type(TypeBuiltin ty);

    [[nodiscard]] OptId<ExecId> default_value_for_type_using_default_contract(TypeId tid, Span span,
                                                                              bool compt);

    /// tries to get the type's actual scope, not its containing scope
    [[nodiscard]] OptId<ScopeId> try_scope_for_type(TypeId tid);

    /// the method that calling a value of this type desugars to, if it has one
    [[nodiscard]] OptId<DefId> try_invoke_method(DefVisitor& def_visitor, TypeId tid);

    /// checks if a (decayed) type matches a struct def
    [[nodiscard]] bool type_matches_struct_def(TypeId tid, DefId did);

    [[nodiscard]] OptId<DefId> try_def_for_type(TypeId tid) const;
    /// like `try_def_for_type`, but anonymous structs have no def
    [[nodiscard]] OptId<DefId> try_nominal_def_for_type(TypeId tid) const;
    /// the resolved intrinsic `Destruct` contract
    [[nodiscard]] OptId<DefId> destruct_contract_did();
    /// gives a struct a `default` (resolved once it's used) unless it has its own
    void register_implicit_default(DefId struct_did, ScopeId scope);
    [[nodiscard]] bool is_implicit_default(DefId did) const;

    [[nodiscard]] OptId<DefId> try_def_for_exec(ExecId eid) const;

    [[nodiscard]] OptId<GenericArgIdSliceId> generic_args_for_def(DefId did) const;
    /// what an instance's `original` is, available even before its def value is set
    [[nodiscard]] OptId<DefId> original_generic_def(DefId instance_did) const {
        return instance_to_generic_def.at(instance_did);
    }
    /// the params that a def's generic args (its own, or else its parent's) are for
    [[nodiscard]] std::optional<IdSlice<GenericParamId>>
    try_generic_params_for_instance_def(DefId did) const;

    [[nodiscard]] CanonicalGenericArgsIdMapId make_generic_args_map_and_get_id();

    [[nodiscard]] InlineIdMap<CanonicalGenericArgsId, DefId>&
    generic_args_map(CanonicalGenericArgsIdMapId id);

    [[nodiscard]] CanonicalGenericArgsId canonical_gen_args(GenericArgIdSliceId slice_id);

    [[nodiscard]] OptId<DefId> try_generic_instantiation(DefVisitor& def_visitor, DefId orig_def_id,
                                                         GenericArgIdSliceId generic_args_id,
                                                         std::optional<Span> request_span
                                                         = std::nullopt);

    [[nodiscard]] Span span_for_gen_args(GenericArgIdSliceId gen_arg_slice) const;

    /// the defs being resolved, innermost last, shared by every visitor so any can report a cycle
    [[nodiscard]] std::vector<DefId>& def_stack() { return resolving_def_stack; }
    [[nodiscard]] OptId<DefId> enter_resolving(DefId did);
    void exit_resolving(OptId<DefId> generic_did);
    struct InstanceResolution {
        OptId<DefId> instance;
        HirSize diag_begin;
        HirId def_begin;
    };
    [[nodiscard]] OptId<DefId> requested_instance_of(DefId did) const;
    [[nodiscard]] InstanceResolution enter_instance_diags(DefId did);
    void exit_instance_diags(InstanceResolution res);
    void record_instance_diags(OptId<DefId> instance, HirSize diag_begin);
    [[nodiscard]] llvm::SmallVector<OptId<DefId>> instances_by_def() const;
    void attach_instantiation_notes();
    void suppress_instantiation_notes(DiagnosticId diag);

    /// adds a function to the vector acting as a list of all functions
    void record_function_def(DefId def_id);

    [[nodiscard]] const std::vector<DefId>& function_defs() const { return all_function_dids; }
    void record_static_var_def(DefId def_id);
    [[nodiscard]] const std::vector<DefId>& static_var_defs() const { return all_static_var_dids; }

    void record_static_struct_member_def(DefId def_id);

    void register_gen_args_for_def(DefId did, GenericArgIdSliceId gen_args_id);

    [[nodiscard]] InlineIdMap<CanonicalGenericArgsId, ExecId>&
    compt_args_map(CanonicalComptArgsIdMapId map_id);

    [[nodiscard]] CanonicalComptArgsIdMapId make_compt_args_map();

    [[nodiscard]] OptId<GenericArgIdSliceId> try_gen_args_for_def(DefId did) const;

    /// recursively searches parents of Defs to find generic args
    [[nodiscard]] OptId<GenericArgIdSliceId> search_for_gen_args_for_def(DefId did) const;

    /// recursively searches parents of Defs to check if any parent on the chain is a generic,
    /// non-concrete def (which can be problematic if this is a raw use of a generic def)
    [[nodiscard]] bool def_or_recursive_parent_of_def_is_unspecialized_generic(DefId did) const;

    [[nodiscard]] bool def_has_unspecialed_generic_parent(DefId did) const;

    /// checks if a struct has a contract
    /// - defaults to returning false if struct_did does not correspond to a struct and same with
    /// contract_did
    /// - during contract impl resolution, misses first resolve the pending impls of the contract
    [[nodiscard]] bool struct_has_contract(DefVisitor& def_visitor, DefId struct_did,
                                           DefId contract_did);

    [[nodiscard]] bool type_has_contract(DefVisitor& def_visitor, TypeId tid, DefId contract_did);

    [[nodiscard]] bool type_is_copyable(TypeId tid);
    /// whether it's fine to leave one uninitialized, i.e. garbage is still a valid value and there
    /// are no field initializers to skip
    [[nodiscard]] bool type_allows_any_bits(TypeId tid);

    [[nodiscard]] OptId<DefId> non_copyable_cause_for_def(DefId did);

    [[nodiscard]] OptId<DefId> drop_glue_for(TypeId tid);

    [[nodiscard]] TypeId drop_normal_type(TypeId tid);

    /// contract -> where it was first satisfied: the contract impl, or the struct for `has` clauses
    /// (tomb if opted out of or failed to be gained)
    using ContractSet = InlineIdMap<DefId, OptTombId<DefId>>;
    [[nodiscard]] HirSize record_contract_clause_spans(llvm::ArrayRef<Span> spans) {
        const auto begin = static_cast<HirSize>(contract_clause_spans.size());
        contract_clause_spans.append(spans.begin(), spans.end());
        return begin;
    }
    [[nodiscard]] Span contract_clause_span(HirSize idx) const {
        return contract_clause_spans[idx];
    }
    [[nodiscard]] ContractSet& contract_set_for_struct_did(DefId struct_did);
    /// gets the contract set and method scope that a type's contract impls register into,
    /// making them for non-struct types on first use
    [[nodiscard]] std::pair<ContractSet&, ScopeId>
    contract_set_and_method_scope_for_type(TypeId tid, Span span);
    void record_contract_impl(DefId did) { contract_impl_dids.push_back(did); }
    [[nodiscard]] const std::vector<DefId>& contract_impls() const { return contract_impl_dids; }
    /// top-level `use` stmts, resolved before anything else so they're order independent
    void record_use(DefId did) { use_dids.push_back(did); }
    [[nodiscard]] const std::vector<DefId>& uses() const { return use_dids; }

    void begin_contract_impl_resolution(std::vector<std::pair<DefId, DefId>> origin_and_impl,
                                        std::vector<DefId> unkeyed_impls);
    void end_contract_impl_resolution();
    /// the generic contract an instantiated contract came from, or itself
    [[nodiscard]] DefId contract_origin(DefId contract_did) const;

    [[nodiscard]] OptId<TypeId> self_type_for_fn(ScopeId scope, const ast_stmt_fn_decl_t* fn_decl);

    /// linearly scans that a name to see if it is contained in a slice of defs
    /// - return an empty optional on miss
    [[nodiscard]] OptId<DefId> linear_name_match_in_def_slice(IdSlice<DefId> defs,
                                                              SymbolId name) const;

    [[nodiscard]] OptId<DefId> find_main_function();

    /// tries to find a layout for a canonical type, but does not calculate anything if it's missing
    [[nodiscard]] OptId<LayoutId> try_layout_for_canon_type(CanonicalTypeId canon_tid) const;

    /// finds (the cached LayoutId) or calculates the LayoutId for a given type
    [[nodiscard]] LayoutId layout_id_for_type(TypeId tid);

    [[nodiscard]] Layout layout_for_type(TypeId tid);
    /// a struct, union, or variant that's part of a circular definition, has a member that failed
    /// to resolve, or holds a poisoned aggregate by value, so its layout can't be calculated
    void poison_aggregate(DefId did) { poisoned_aggregates.insert(did); }
    [[nodiscard]] bool is_poisoned_aggregate(DefId did) const {
        return poisoned_aggregates.contains(did);
    }
    /// whether a type is (thru arrays and deftypes) a poisoned aggregate
    [[nodiscard]] bool type_is_poisoned_aggregate(TypeId tid) const;
    /// the struct, union, or variant a type holds by value (thru arrays and deftypes)
    [[nodiscard]] OptId<DefId> try_held_def_for_type(TypeId tid) const;

    /// a struct or variant whose `requires` is false, so that its methods (and its nested structs'
    /// methods) aren't checked, since they'd only cascade
    void mark_requires_unmet(DefId did) { requires_unmet_dids.insert(did); }
    [[nodiscard]] bool requires_unmet(DefId did) const { return requires_unmet_dids.contains(did); }
    [[nodiscard]] bool parent_requires_unmet(DefId did) const {
        for (OptId<DefId> parent = def(did).parent; parent.has_value();
             parent = def(parent.as_id()).parent) {
            if (requires_unmet(parent.as_id())) {
                return true;
            }
        }
        return false;
    }

    void put_layout_for_canon_type(CanonicalTypeId canon_tid, LayoutId lay_id);

    /// trys to build a deduction guide for a function
    /// - if `thru_return_type`, generic params the args don't give come from the return type, whose
    ///   expected type is then given after the args' types
    [[nodiscard]] OptId<DeductionGuideId>
    try_deduction_guide_for_function(const ast_stmt_fn_decl_t* stmt,
                                     IdSlice<GenericParamId> gen_params,
                                     bool thru_return_type = false);

    [[nodiscard]] std::optional<IdSlice<GenericParamId>>
    try_generic_params_for_def(DefId did) const;
    [[nodiscard]] bool type_mentions_any(const ast_type_t* type, llvm::ArrayRef<SymbolId> names);
    [[nodiscard]] llvm::SmallVector<StructDeftype, 4> deftypes_in_struct(DefId struct_did);
    /// makes a generic param's arg locable by its name
    void insert_gen_arg_into_scope(const GenericParam& param, GenericArg arg, DefId parent,
                                   ScopeId scope);

    [[nodiscard]] OptId<DeductionGuideId>
    try_deduction_guide_for_params(ast_slice_of_params_t params, IdSlice<GenericParamId> gen_params,
                                   bool self_is_generic = false,
                                   const GuideSurroundings* surroundings = nullptr,
                                   const ast_type_t* return_type = nullptr);

    /// generic args of the one instance of `generic_contract_did` that `tid` has, else ones its
    /// methods imply and that it then satisfies; `any` takes one of them when there's several
    [[nodiscard]] OptId<GenericArgIdSliceId> try_contract_gen_args(DefVisitor& def_visitor,
                                                                   TypeId tid,
                                                                   DefId generic_contract_did,
                                                                   bool any = false);

    [[nodiscard]] bool param_binds_generic(DefId func_did, SymbolId param_name);
    [[nodiscard]] std::optional<HirSize> pack_param_index(DefId func_did);
    /// param types as contracts compare them, where a pack param contributes its tuple's members
    [[nodiscard]] IdSlice<TypeId> contract_param_types(DefId func_did);
    [[nodiscard]] OptId<DeductionGuideId>
    try_deduction_guide_for_type(const ast_type_t* type, IdSlice<GenericParamId> gen_params);

    [[nodiscard]] const ast_stmt_t* find_generic_variant_field_decl(DefId generic_variant_did,
                                                                    SymbolId field_sid);
    [[nodiscard]] const ast_stmt_fn_decl_t*
    find_generic_struct_static_fn_decl(DefId generic_struct_did, SymbolId fn_sid);

    /// trys to build a deduction guide for a struct
    [[nodiscard]] OptId<DeductionGuideId>
    try_deduction_guide_for_struct(const ast_stmt_struct_decl_t* stmt,
                                   IdSlice<GenericParamId> gen_params);

    // freeze a vector (llvm::SmallVector) into an IdSlice for leaner storage
    template <IsId I>
    [[nodiscard]] IdSlice<I> freeze_id_vec(const llvm::SmallVectorImpl<I>& vec)
        requires is_any_of_v<I, TypeId, ExecId, DefId, GenericArgId, FileId, SymbolId,
                             GenericParamId, LayoutId, Offset, DeductionStepId>
    {
        if constexpr (std::is_same_v<I, TypeId>) {
            return type_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, ExecId>) {
            return exec_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, DefId>) {
            return def_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, GenericArgId>) {
            return generic_arg_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, FileId>) {
            return file_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, SymbolId>) {
            return symbol_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, GenericParamId>) {
            return generic_param_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, LayoutId>) {
            return layout_ids.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, Offset>) {
            return offsets.freeze_small_vec(vec);
        } else if constexpr (std::is_same_v<I, DeductionStepId>) {
            return deduction_step_ids.freeze_small_vec(vec);
        } else {
            static_assert(false, "tried to freeze a vector of an unconsidered hir::Id type");
        }
    }

    template <IsId I>
    [[nodiscard]] IdSlice<I> freeze_id_vec(std::initializer_list<I> list)
        requires is_any_of_v<I, TypeId, ExecId, DefId, GenericArgId, FileId, SymbolId,
                             GenericParamId, LayoutId, Offset, DeductionStepId>
    {
        return freeze_id_vec(llvm::SmallVector<I>{list});
    }

    [[nodiscard]] OffsetSliceId emplace_offset_vec(const llvm::SmallVectorImpl<Offset>& vec) {
        return offset_slices.emplace_and_get_id(freeze_id_vec(vec));
    }

    [[nodiscard]] IdSlice<Offset> offset_slice(OffsetSliceId offset_slice_id) {
        return offset_slices.at(offset_slice_id);
    }

    void register_offset_slice(DefId did, OffsetSliceId offset_slice_id) {
        def_id_to_offset_slice.insert(did, offset_slice_id);
    }

    void register_canon_offset_slice(CanonicalTypeId canon_tid, OffsetSliceId offset_slice_id) {
        canon_tid_to_offset_slice.insert(canon_tid, offset_slice_id);
    }

    [[nodiscard]] OptId<OffsetSliceId> offset_slice_for_def(DefId did) {
        return def_id_to_offset_slice.at(did);
    }

    /// may only yield a value for TypeStruct and TypeVariant types
    [[nodiscard]] OptId<OffsetSliceId> offset_slice_for_type(TypeId tid);

    void register_deduction_guide_for_def(DefId did, DeductionGuideId guide_id) {
        def_to_deduction_guides.insert(did, guide_id);
    }

    [[nodiscard]] OptId<DeductionGuideId> deduction_guide_for_def(DefId did) {
        return def_to_deduction_guides.at(did);
    }

    [[nodiscard]] IdSlice<DeductionStepId> deduction_guide(DeductionGuideId gid) {
        return deduction_guides.at(gid);
    }

    [[nodiscard]] DeductionStep deduction_step(DeductionStepId step_id) {
        return deduction_steps.at(step_id);
    }

    [[nodiscard]] DeductionStepId deduction_step_id(IdIdx<DeductionStepId> step_idx) {
        return deduction_step_ids.at(step_idx);
    }

    [[nodiscard]] DeductionStep deduction_step(IdIdx<DeductionStepId> step_idx) {
        return deduction_steps.at(deduction_step_id(step_idx));
    }

    [[nodiscard]] OptId<TypeId> infer_type_from_exec(ExecId eid);

    /// does not emit diagnostics on failure
    [[nodiscard]] bool is_convertible_to(ExecId eid, TypeId into_tid);
    /// does not emit diagnostics on failure
    [[nodiscard]] OptId<ExecId> try_convert_to(ExecId eid, TypeId into_tid);

    [[nodiscard]] const llvm::SmallVectorImpl<hir::DiagnosticId>&
    diagnostics_for_file(hir::FileId fid) const;

    [[nodiscard]] const compiler_error_list_t& parser_diagnostics_for_file(hir::FileId fid) const;

    [[nodiscard]] static std::string message_for_parser_diagnostic(const compiler_error_t& err);

    /// gets a pretty preview for an hir::Def
    /// note: does not have a trailing newline
    [[nodiscard]] std::string pretty_preview_for_def(DefId did, string_preview_mode preview_mode
                                                                = string_preview_mode::ticks_bear);

    /// indicates if a value semantically (could have)/has an address, or is not temporary
    [[nodiscard]] bool is_lvalue(ExecId eid);

    [[nodiscard]] bool is_rvalue(ExecId eid) { return !is_lvalue(eid); }

    [[nodiscard]] OptId<ExecId> try_fetch_cached_members_of(DefId did) const;
    [[nodiscard]] OptId<ExecId> try_fetch_cached_statics_of(DefId did) const;
    void insert_members_of(DefId did, ExecId eid);
    void insert_statics_of(DefId did, ExecId eid);

    [[nodiscard]] static constexpr FileId root_file() { return FileId{1}; }

  private:
    // containers:
    // ~~~~~~~~~~~~~~~~~ file stuff ~~~~~~~~~~~~~~~~~~~
    IdVector<FileId> file_ids;
    NodeVector<File> files;
    DataArena id_map_arena;
    IdHashMap<SymbolId, FileId> symbol_id_to_file_id_map;
    NodeVector<FileAst> file_asts;
    DataArena intrinsic_files_set_arena;
    IdSet<SymbolId> intrinsic_files;
    /// in-memory file contents that take precedence over the disk (usually empty)
    std::vector<SourceOverlay> source_overlays;

    /// FileId -> IdSlice<FileId> since all importees are always known when lowering a given
    /// file
    IdVecMap<FileId, IdSlice<FileId>> importer_to_importees;
    /// FileId -> llvm::SmallVector<FileId> since this will be updated less predictably
    IdVecMap<FileId, llvm::SmallVector<FileId>> importee_to_importers;
    // maps a FileId to a list of diagnostics
    IdVecMap<FileId, llvm::SmallVector<DiagnosticId>> file_to_diagnostics;
    /// origin file -> generic -> instances made for requests starting there
    IdVecMap<FileId, BackedInlineIdMap<DefId, CountId>> file_to_generic_inst_cnts;
    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

    // for tracking all functions (which are rather important)
    std::vector<DefId> all_function_dids;
    std::vector<DefId> all_static_var_dids;
    std::vector<DefId> static_struct_member_dids;

    // ~~~~~~~~~~~~~~~~~~~~~ scopes ~~~~~~~~~~~~~~~~~~~~~~~
    DataArena scope_arena;
    NodeVector<Scope> scopes;
    std::unique_ptr<DataArena> temp_scope_arena;
    DataArena move_maps_arena;
    NodeVector<MoveMap> move_maps;
    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
    /// const char* -> hir::SymbolId
    DataArena symbol_storage_arena;
    DataArena symbol_map_arena;
    SymbolHashMap str_to_symbol_id_map;
    IdVector<SymbolId> symbol_ids;
    NodeVector<Symbol> symbols;

    IdVector<ExecId> exec_ids;
    NodeVector<Exec> execs;
    StableIdVecMap<ExecIdSliceId, IdSlice<ExecId>> exec_slices;

    NodeVector<Block> blocks;

    // ~~~~ defs ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
    IdVector<DefId> def_ids;
    NodeVector<Def> defs;

    /// indicated whether this node is unvisited, visited during top-level resolution, or
    /// resolved
    IdVecMap<DefId, Def::resol_state> def_resol_states; // index with DefId
    /// cached dense mapping of DefIds to AST nodes for fast resolution, this mapping should
    /// never be serialized
    IdVecMap<DefId, const ast_stmt_t*> def_ast_nodes;
    using ExprId = Id<const ast_expr_t*>;
    IdVecMap<ExprId, const ast_expr_t*> exprs;
    DataArena def_to_exprs_arena;
    IdHashMap<DefId, ExprId> def_to_exprs;
    /// tracks whether a defintion is used/unused/modified (for tracking dead definitions)
    IdVecMap<DefId, Def::mention_state> def_mention_states;

    /// for tracking DefId -> ScopeId for structs during the top level resolution
    IdHashMap<DefId, ScopeId> def_to_scope;

    IdHashMap<DefId, ScopeId> def_to_scope_for_funcs;

    // for storing ordered defs (namely ordered member definitions)
    IdVecMap<OrderedDefSliceId, IdSlice<DefId>> ordered_def_slices;
    // for accessing ordered def slices corresponding to a given DefId
    IdHashMap<DefId, OrderedDefSliceId> def_to_ordered_def_slice_id;

    // for accessing static def slices corresponding to a given DefId (namely structs)
    IdHashMap<DefId, OrderedDefSliceId> def_to_static_def_slice_id;

    DataArena contract_set_arena;
    llvm::SmallVector<Span, 0> contract_clause_spans;
    using ContractSetId = Id<ContractSet>;
    DataArena struct_did_to_contract_set_id_arena;
    IdHashMap<DefId, ContractSetId> struct_did_to_contract_set_id;
    StableIdVecMap<ContractSetId, ContractSet> contract_sets;
    IdHashMap<CanonicalTypeId, ContractSetId> canon_tid_to_contract_set_id;
    IdHashMap<CanonicalTypeId, ScopeId> canon_tid_to_method_scope;
    std::vector<DefId> contract_impl_dids;
    std::vector<DefId> use_dids;
    std::vector<DefId> resolving_def_stack;
    BackedInlineIdSet<DefId> poisoned_aggregates;
    BackedInlineIdSet<DefId> requires_unmet_dids;
    bool resolving_contract_impls = false;
    OptId<DefId> implicit_default{};
    [[nodiscard]] bool struct_has_registered_contract(DefId struct_did, DefId contract_did);
    [[nodiscard]] bool type_has_registered_contract(TypeId tid, DefId contract_did);
    /// resolves the pending impls that could give a type `contract_did`, returns if any were
    [[nodiscard]] bool resolve_pending_impls_of(DefVisitor& def_visitor, DefId contract_did);
    /// sorted by origin
    std::vector<std::pair<DefId, DefId>> pending_impls_by_contract_origin;
    std::vector<DefId> unkeyed_pending_impls;
    DataArena def_to_non_copyable_cause_arena;
    IdHashMap<DefId, DefId> def_to_non_copyable_cause;
    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

    // types ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
    IdVector<TypeId> type_ids;
    NodeVector<Type> types;

    // maps a canonical type back to its first TypeId mention so the type's structure can be
    // rebuilt even if only its canonical value is known
    IdVecMap<CanonicalTypeId, TypeId> canonical_to_type_id;
    DataArena canonical_type_table_arena;
    CanonicalTypeTable canonical_type_table;

    // generics ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

    IdVector<GenericArgId> generic_arg_ids;
    NodeVector<GenericArg> generic_args;

    // generic arg canonicalization
    DataArena generic_args_arena;

    // for getting the concrete defs from generic args (routed thru an unspecialized generic
    // defs that has a map to it's child concrete defs)
    StableIdVecMap<CanonicalGenericArgsIdMapId, InlineIdMap<CanonicalGenericArgsId, DefId>>
        canonical_generic_args_id_to_def_id_map;

    DataArena compt_args_arena;

    StableIdVecMap<CanonicalGenericArgsIdMapId, InlineIdMap<CanonicalGenericArgsId, ExecId>>
        canonical_compt_args_id_to_exec_id_map;

    // for structurally reverse engineering canonical args
    IdVecMap<CanonicalGenericArgsId, GenericArgIdSliceId> canonical_generic_args_to_first_instance;

    // for keys in the generic arg map
    IdVecMap<GenericArgIdSliceId, IdSlice<GenericArgId>> generic_arg_id_slices;

    // storage for the generic args table
    DataArena canonical_generic_args_table_arena;

    // main table for mapping a GenericArgIdSliceId to a CanonicalGenericArgsId
    CanonicalComptArgsTable canonical_compt_args_table;

    IdVector<GenericParamId> generic_param_ids;
    NodeVector<GenericParam> generic_params;
    // generic param defaults
    BackedInlineIdMap<GenericParamId, GenericArgId> gen_param_defaults;

    DataArena def_to_gen_args_arena;
    IdHashMap<DefId, GenericArgIdSliceId> def_to_gen_args;

    std::vector<OptId<TypeId>> exec_to_type_id;

    DataArena cache_members_of_arena;
    DataArena cached_statics_of_arena;
    IdHashMap<DefId, ExecId> cached_members_of;
    IdHashMap<DefId, ExecId> cached_statics_of;

    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

    // layout related stuff
    NodeVector<Layout> layouts;
    IdVector<LayoutId> layout_ids;
    DataArena canon_type_ids_to_layout_ids_arena;
    IdHashMap<CanonicalTypeId, LayoutId> canon_type_ids_to_layout_ids;
    IdVector<Offset> offsets;
    StableIdVecMap<OffsetSliceId, IdSlice<Offset>> offset_slices;
    DataArena def_id_to_offset_slice_arena;
    IdHashMap<DefId, OffsetSliceId> def_id_to_offset_slice;
    DataArena canon_tid_to_offset_slice_arena;
    IdHashMap<CanonicalTypeId, OffsetSliceId> canon_tid_to_offset_slice;
    DataArena canon_tid_to_drop_glue_arena;
    IdHashMap<CanonicalTypeId, DefId> canon_tid_to_drop_glue;

    // for getting the scope for a given
    StableIdVecMap<FileId, std::vector<SpanScopePair>> file_to_spans_to_scopes;
    /// file_to_spans_to_scopes is (lazily) sorted by scope_for_span, registration invalidates it
    bool spans_to_scopes_sorted{false};

    // for storing generic deduction steps
    NodeVector<DeductionStep> deduction_steps;
    IdVector<DeductionStepId> deduction_step_ids;
    StableIdVecMap<DeductionGuideId, IdSlice<DeductionStepId>> deduction_guides;
    DataArena def_to_deduction_guides_arena;
    IdHashMap<DefId, DeductionGuideId> def_to_deduction_guides;

    // for levenshtein distance scratch
    llvm::SmallVector<HirSize, 64> lev_dist_scratch{};
    static constexpr HirSize MAX_LEVEN_SEARCHES = 64;
    struct LevenSearch {
        using id_type = Id<LevenSearch>;
        FileId file_id;
        HirSize span_start;
        IdSlice<SymbolId> path;
        Span base_decl;
        OptId<SymbolId> match_sid;
        OptId<DefId> match_did;
        OptId<id_type> next;
    };
    IdHashMap<SymbolId, LevenSearch::id_type> symbol_to_leven_search;
    IdHashMap<DefId, CountId> generic_def_to_resolving_cnt;
    IdHashMap<DefId, DefId> instance_to_generic_def;
    struct InstanceRequest {
        std::optional<Span> span;
        OptId<DefId> requester;
        /// file the request chain started in
        FileId origin;
    };
    struct InstanceDiagRange {
        OptId<DefId> instance;
        HirSize begin;
        HirSize end;
    };
    struct InstanceDefRange {
        OptId<DefId> instance;
        HirId begin;
        HirId end;
    };
    llvm::SmallVector<InstanceRequest> instance_requests;
    IdHashMap<DefId, CountId> instance_to_request;
    llvm::SmallVector<OptId<DefId>> active_instances;
    llvm::SmallVector<InstanceDiagRange> instance_diag_ranges;
    llvm::SmallVector<InstanceDefRange> instance_def_ranges;
    llvm::SmallVector<DiagnosticId> diags_without_instantiation_notes;
    llvm::SmallVector<LevenSearch, MAX_LEVEN_SEARCHES> leven_search_cache;

    // generic tracking
    // checking generic instantiation depth
    std::vector<DiagnosticId> critical_diagnostics{};
    static constexpr HirSize MAX_GENERIC_INST_DEPTH = 200;
    static constexpr HirSize MAX_INSTS_PER_GENERIC_DEF = 4096; // per origin file
    HirSize generic_inst_depth{};

    // for parallel ast building
    /// canonical path -> ast. never erase: keys are borrowed as the asts' file names
    llvm::StringMap<std::optional<FileAst>> prefetched_asts;
    /// import path expr -> canonical path, or empty if it was already reported
    llvm::DenseMap<const ast_expr_t*, std::string> prefetched_import_paths;

    // for abi styuff, these are usually the same:
    HirSize pointer_size_bytes_;
    HirSize register_size_bytes_;
    HirSize align_of_64_bit_types_;

    // error tracking ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
    NodeVector<Diagnostic> diagnostics;
    std::array<int, 4> duplicate_diag_cnts{};
    StableIdVecMap<DiagnosticId, uint8_t> diagnostics_used;
    HirSize warning_cnt{};
    HirSize note_cnt{};
    HirSize help_cnt{};
    HirSize normal_error_cnt{};
    HirSize fatal_error_cnt{};

    // args (passed in at construction)
    const bearc_args_t& args;
    std::filesystem::path bear_dir;

    // args/flags ~~~~~~~~~~~~~

    // for checking and setting the local only_one_context_instance on init
    static std::atomic<bool> one_instance_status;

    const bool only_one_context_instance;

    static constexpr size_t BUILTIN_TYPE_COUNT = static_cast<size_t>(builtin_type::boolean) + 1;
    std::array<TypeId, BUILTIN_TYPE_COUNT> builtin_tids{};
    std::array<SymbolId, BUILTIN_TYPE_COUNT> builtin_sids{};
    TypeId var_tid;
    TypeId mut_var_tid;
    bool register_spans{false};
    SpanIndex<ExecId> exec_spans;
    SpanIndex<TypeId> type_spans;
    SpanIndex<DefId> def_spans;
    /// indexes a def by its span (once emplaced), returns it
    DefId index_def(DefId did);
    SpanSolve solve{};
    HirSize solve_cnt{};

    bool compact_diagnostics{false};
    bool terse{false};
    bool strict_syntax{false};
    bool all_src_locs{false};
    bool warn_cyclic_imports{false};
    bool is_debug_build_{false};
    bool warn_unused{true};

    // ^^^^^^^^^^^^^^^^^^^^^^^^^

    [[nodiscard]] FileId provide_root_file(const char* file_name);
    /// forceably emplaces ast, not checking if it has already been processed. This function is
    /// wrapped by file handling logic and should thus not be used directly anywhere else
    /// gets the overlaid src for a path, or nullptr if the file should be read from disk
    [[nodiscard]] const char* try_overlay_src_for(SymbolId path) const;
    [[nodiscard]] const char* try_overlay_src_for(std::string_view path) const;
    void register_importer(FileId importee, FileId importer);
    void report_cycle(llvm::SmallVectorImpl<FileId>& import_stack, const ast_expr_t* import_path);
    /// the `str` an import's path expression solves to
    [[nodiscard]] OptId<SymbolId> solve_import_path(FileId importer_id, const ast_expr_t* path);
    /// the canonical path an import names, reporting unsolvable paths and missing files
    [[nodiscard]] OptId<SymbolId> resolve_import_path(FileId importer_id, const ast_expr_t* path);
    /// parses every file reachable from `root_id` on a thread pool
    void prefetch_import_graph(FileId root_id);
    /// doesn't touch the context, so it's thread safe. nullopt for bad escapes and missing files
    [[nodiscard]] std::optional<std::filesystem::path>
    try_resolve_import_lit(const token_t* path_tkn, std::string_view importer) const;
    using ImportPaths = llvm::SmallVector<std::pair<const ast_expr_t*, std::string>>;
    /// doesn't touch the context, so it's thread safe. paths that aren't literals go in `unsolved`
    [[nodiscard]] ImportPaths import_paths_of(const FileAst& ast, std::string_view path,
                                              std::vector<const ast_expr_t*>& unsolved) const;
    void report_generic_inst_limit(Span span);
    [[nodiscard]] DefId outermost_generic_def(DefId generic_did) const;
    [[nodiscard]] OptId<DefId> make_new_generic_instantiation(
        DefVisitor& def_visitor, DefId did, GenericArgIdSliceId gen_args_id,
        InlineIdMap<CanonicalGenericArgsId, DefId>& instances, std::optional<Span> request_span);
    [[nodiscard]] std::optional<Span> request_span_from_gen_args(DefId generic_did,
                                                                 GenericArgIdSliceId gen_args_id);
    [[nodiscard]] const InstanceRequest* instance_request(DefId instance) const;
    /// file the current request chain started in, `request_file` if there's no chain
    [[nodiscard]] FileId request_origin(FileId request_file) const;

    // assumes generic args have already been validated
    void insert_gen_args_into_scope(DefId orginal_generic_did, DefId instance_did, ScopeId scope,
                                    GenericArgIdSliceId gen_args_id);

    // true on valid, else false
    [[nodiscard]] GenericArgIdSliceId
    value_gen_args_as_param_types(DefId did, GenericArgIdSliceId gen_args_id);
    [[nodiscard]] bool validate_gen_args_for_def(DefVisitor& def_visitor, DefId did,
                                                 GenericArgIdSliceId gen_args_id);

    [[nodiscard]] OptId<DefId> try_generic_parent_for_def(DefId did) const;

    /// returns 0 on none, else returns the number of generic params
    [[nodiscard]] HirSize try_num_generic_params_for_def(DefId did) const;

    [[nodiscard]] OptId<DefId> try_instantiate_def_on_scoped_lookup_if_needed(
        DefVisitor& def_visitor, TickableGenArgSlice& targs, DefId orig_did, bool last,
        OptId<GenericArgIdSliceId>* maybe_partial_out = nullptr);

    void register_intrinsic_files();
    /// fills `std..env` from `-D`s, and the environment if it's forwarded
    void register_env_vars();

    [[nodiscard]] bool array_len_names(const ast_type_t* type, SymbolId sid);
    [[nodiscard]] OptId<DeductionStepId> recursive_deduction_step_helper_for_params(
        DeductionStep step, ast_slice_of_params_t params, const ast_type_t* curr_type, SymbolId sid,
        bool nested = false, IdSlice<GenericParamId> self_params = {}, GuideDeftypes deftypes = {});
    [[nodiscard]] OptId<DeductionStepId> try_deduction_step_into_generic_args(
        DeductionStep step, ast_slice_of_params_t params, ast_slice_of_generic_args_t gen_args,
        SymbolId sid, IdSlice<GenericParamId> self_params, GuideDeftypes deftypes);
    [[nodiscard]] OptId<DeductionStepId>
    try_deduction_step_thru_bounds(ast_slice_of_params_t params, SymbolId sid,
                                   const GuideSurroundings& surroundings, GuideDeftypes deftypes);
    [[nodiscard]] OptId<GenericArgIdSliceId>
    try_infer_contract_gen_args(DefVisitor& def_visitor, TypeId tid, DefId generic_contract_did);
    /// copies `chain`, swapping its terminal step for `tail` at the same arg and depth
    [[nodiscard]] DeductionStepId splice_deduction_step(DeductionStepId chain, DeductionStep tail);
    [[nodiscard]] OptId<DeductionStepId>
    recursive_deduction_step_helper_for_stmts(DeductionStep step, ast_slice_of_stmts_t stmts,
                                              const ast_type_t* curr_type, SymbolId sid,
                                              bool nested = false);

    /// private helper that calculates the type of some exec.
    /// note: `infer_type_from_exec` is what should be used since that properly internally caches
    /// types
    [[nodiscard]] OptId<TypeId> do_type_inference_from_exec(ExecId eid);

    /// true on failure, else false
    bool ensure_has_main_if_exe_build();
};

} // namespace hir

#endif
