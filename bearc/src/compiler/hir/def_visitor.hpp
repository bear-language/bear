//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_DEF_VISITOR_HPP
#define COMPILER_HIR_DEF_VISITOR_HPP

#include "compiler/ast/stmt.h"
#include "compiler/hir/def.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <optional>

namespace hir {

class Context;

class DefVisitor {

    Context& context;
    // for tracking the stack of defs to report circular defs
    std::vector<DefId>& def_stack;
    bool began_resolution;

    DefId resolve_def(DefId did);
    void report_cycle(DefId culprit,
                      diag_code code = diag_code::circular_definition_layout_cannot_be_resolved);
    [[nodiscard]] std::optional<IdSlice<GenericParamId>>
    resolve_generic_params(FileId fid, ScopeId scope, ast_slice_of_generic_params_t gen_params);
    [[nodiscard]] OptId<GenericParamId>
    resolve_generic_param(FileId fid, ScopeId scope, const ast_generic_parameter_t* gen_param);
    [[nodiscard]] IdSlice<DefId>
    resolve_contracts_for_generic_param(FileId fid, ScopeId scope, ast_slice_of_exprs_t contracts);
    DiagnosticId note_first_satisfied_here(DefId source, DefId contract_did);
    DiagnosticId note_first_satisfied_here(Span span, DefId contract_did);
    [[nodiscard]] OptId<DefId> resolve_contract_ref(FileId fid, ScopeId scope,
                                                    const ast_expr_t* contract,
                                                    DiagLinker& dlinker);
    struct StructContracts {
        IdSlice<DefId> dids;
        HirSize spans_begin;
    };
    [[nodiscard]] StructContracts
    supply_and_get_contracts_for_struct(ScopeId containing_scope, DefId did,
                                        ast_slice_of_exprs_t contracts);
    void resolve_contract_impl(DefId did, const ast_stmt_contract_impl_t& impl);
    void satisfy_contract_impl(DefId did);
    /// resolve all recorded `use` stmts, retrying until no more progress is made so that chained,
    /// so they're non-order dependent
    void resolve_pending_uses();
    /// index contract impls by their contract's origin (by name only, w/o instantiating anything)
    /// and begin contract impl resolution w/ it
    void begin_contract_impl_resolution();
    /// whether a pending `use` stmt's path can currently be found, and (for wildcards) whether its
    /// source scope has no pending uses into it
    [[nodiscard]] bool use_is_ready(DefId use_did, const std::vector<DefId>& pending);
    [[nodiscard]] bool parent_is_contract(const Def& def);
    [[nodiscard]] OptId<DefId> try_instance_for_contract_fn(DefId generic_fn_did, DefId ct_func_did,
                                                            Span request_span);
    /// try to satisfy a contract for `self_tid` with the functions in `scope`, where `owner_did` is
    /// the struct or contract impl providing them
    /// returns at the first failure w/o diagnosing unless `diag`; `gaining` doesn't instantiate
    /// generic functions, since that'd diagnose things the type never promised
    bool try_satisfy_contract(DefId owner_did, ScopeId scope, TypeId self_tid, DefId contract_did,
                              bool diag = true, bool gaining = false);

    /// whether a `requires` (nullable) doesn't come out true
    [[nodiscard]] bool requires_unmet(FileId fid, ScopeId scope, const ast_expr_t* requires_expr);
    /// a false `requires` clause's message, if it has one
    [[nodiscard]] OptId<SymbolId> solve_requires_msg(FileId fid, ScopeId scope,
                                                     const ast_requires_clause_t& clause);
    /// checks a struct or variant's `requires` (nullable), diagnosing unless it did so itself, e.g.
    /// thru `@err`
    void check_requires(DefId did, ScopeId scope, const ast_requires_clause_t& clause);

    /// try to satisfy contracts for a struct upon construction
    bool try_satisfy_contracts(DefId struct_did, ScopeId scope, TypeId self_tid,
                               IdSlice<DefId> contract_dids);

    [[nodiscard]] OptId<DefId> resolve_param(FileId fid, ScopeId scope, const ast_param_t* param);
    [[nodiscard]] OptId<DefId> resolve_param(TypeId tid, SymbolId name, Span span);

    void resolve_fn_body(FileId fid, DefId func_did);

    void resolve_fn_body_expr(FileId fid, DefId func_did);

    void resolve_fn_body_block(FileId fid, DefId func_did);
    void insert_param(DefId func_did, ScopeId func_scope, DefId param_did);

  public:
    [[nodiscard]] DefVisitor(Context& context);
    [[nodiscard]] Context& get_context() { return context; }
    DefId visit_and_resolve_if_needed(DefId def);
    void resolve_top_level_definitions();
    /// visit a DefId where the def being visited is depended on by the visitor
    DefId visit_as_dependent(DefId def);
    /// whether `tid` has `contract_did`, gaining it if it satisfies it (checked once per type)
    [[nodiscard]] bool type_has_or_gains_contract(TypeId tid, DefId contract_did, bool diag);
    [[nodiscard]] bool all_members_have_contract(TypeId tid, DefId contract_did);

    DefId visit_and_check_for_circular_instantiation(DefId def);

    DefId visit_as_independent(DefId def);

    DefId visit_as_mutator(DefId def);

    /// visit when not all info is need (i.e. just validate existence for pointers/references)
    DefId visit_as_transparent(DefId def) noexcept;

    [[nodiscard]] DefFunction::ParamResolResult
    resolve_params(FileId fid, ScopeId scope, DefId func_def, ast_slice_of_params_t params,
                   OptId<TypeId> self_type = std::nullopt);

    void resolve_use_stmt(FileId fid, ScopeId scope, const ast_stmt_t* stmt);
};

} // namespace hir

#endif
