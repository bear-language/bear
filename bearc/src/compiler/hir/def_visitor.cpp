//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/def_visitor.hpp"
#include "compiler/ast/expr.h"
#include "compiler/ast/stmt.h"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/deduction.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/inline_id_map.hpp"
#include "compiler/hir/run_time_solver.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/type_resolver.hpp"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <algorithm>
#include <cassert>
#include <optional>
#include <stddef.h>

namespace hir {

namespace {

struct AssocTypeMention {
    OptId<DefId> assoc;
    TypeId fn_tid;
};

/// walks both through refs, pointers, arrays, and slices to where `ct_tid` mentions an associated
/// type, if it does
AssocTypeMention find_associated_type(const Context& context, TypeId ct_tid, TypeId fn_tid) {
    OptId<TypeId> ct{ct_tid};
    OptId<TypeId> fn{fn_tid};
    while (ct.has_value() && fn.has_value()) {
        if (const auto assoc = context.try_associated_type(ct.as_id())) {
            return {.assoc = assoc, .fn_tid = fn.as_id()};
        }
        ct = context.type(ct.as_id()).try_inner();
        fn = context.type(fn.as_id()).try_inner();
    }
    return {.assoc = {}, .fn_tid = fn_tid};
}

/// deftypes and non-generic structs, variants, and unions
OptId<TypeId> try_type_for_type_def(Context& context, DefId did) {
    const Span span = context.name_span_for_def(did);
    if (context.def(did).holds<DefDeftype>()) {
        return context.def(did).as<DefDeftype>().type;
    }
    if (context.is_struct(did)) {
        return context.emplace_type(TypeStruct{.def_id = did, .gen_args_slice = {}}, span, false);
    }
    if (context.is_variant(did)) {
        return context.emplace_type(TypeVariant{.def_id = did, .gen_args_slice = {}}, span, false);
    }
    if (context.is_union(did)) {
        return context.emplace_type(TypeUnion{.def_id = did}, span, false);
    }
    return {};
}

template <typename F>
void for_each_signature_pair(Context& context, DefId ct_did, DefId fn_did, F&& f) {
    const auto sig = [&](DefId did) -> std::pair<IdSlice<TypeId>, OptId<TypeId>> {
        const Def& d = context.def(did);
        if (d.holds<DefFunction>()) {
            return {context.contract_param_types(did), d.as<DefFunction>().return_type};
        }
        if (d.holds<DefFunctionPrototype>()) {
            return {d.as<DefFunctionPrototype>().param_types,
                    d.as<DefFunctionPrototype>().return_type};
        }
        return {};
    };
    const auto [ct_params, ct_ret] = sig(ct_did);
    const auto [fn_params, fn_ret] = sig(fn_did);
    for (HirSize i = 0; i < std::min(ct_params.len(), fn_params.len()); ++i) {
        f(context.type_id(ct_params.get(i)), context.type_id(fn_params.get(i)));
    }
    if (ct_ret.has_value() && fn_ret.has_value()) {
        f(ct_ret.as_id(), fn_ret.as_id());
    }
}

/// `!Foo` opts out of `Foo`
bool is_opt_out(const ast_expr_t* contract) { return contract->type == AST_EXPR_PRE_UNARY; }

const ast_expr_t* without_opt_out(const ast_expr_t* contract) {
    return is_opt_out(contract) ? contract->expr.unary.expr : contract;
}

} // namespace

DefVisitor::DefVisitor(Context& context)
    : context{context}, def_stack{context.def_stack()}, began_resolution{false} {}

void DefVisitor::resolve_top_level_definitions() {
    assert(!this->began_resolution && "already began resolving top level declarations");
    this->began_resolution = true;
    // uses first, since everything after can rely on them for lookups
    resolve_pending_uses();
    // index loops since impls can be recorded mid-resolution (invalidating iterators)
    begin_contract_impl_resolution();
    for (size_t i = 0; i < context.contract_impls().size(); i++) {
        visit_as_independent(context.contract_impls()[i]);
    }
    context.end_contract_impl_resolution();
    for (size_t i = 0; i < context.contract_impls().size(); i++) {
        satisfy_contract_impl(context.contract_impls()[i]);
    }
    auto last_top_level = context.end_def_id();
    for (auto d = context.begin_def_id(); d != last_top_level; d++) {
        if (!context.parent_requires_unmet(d) && !context.is_implicit_default(d)) {
            visit_as_independent(d);
        }
    }
}
DefId DefVisitor::visit_and_resolve_if_needed(DefId def) {
    const auto resol_st = context.resol_state_of(def);
    if (resol_st == Def::resol_state::resolved || resol_st == Def::resol_state::in_progress
        || resol_st == Def::resol_state::attempting_insantiation) {
        return def;
    }
    if (const OptId<DefId> parent = context.def(def).parent;
        parent.has_value() && context.def_ast_node(parent.as_id())
        && (context.is_struct_def(parent.as_id()) || context.is_variant_def(parent.as_id())
            || context.is_contract_impl_def(parent.as_id()))
        && context.resol_state_of(parent.as_id()) == Def::resol_state::top_level_visited) {
        visit_and_resolve_if_needed(parent.as_id());
        const auto after_parent = context.resol_state_of(def);
        if (after_parent == Def::resol_state::resolved
            || after_parent == Def::resol_state::in_progress
            || after_parent == Def::resol_state::attempting_insantiation) {
            return def;
        }
    }
    def_stack.push_back(def);
    const OptId<DefId> resolving_generic = context.enter_resolving(def);
    const Context::InstanceResolution instance = context.enter_instance_diags(def);
    context.set_resol_state_of(def, Def::resol_state::in_progress);
    const SpanSolve outer_solve = context.enter_solve(def);
    auto d = resolve_def(def);
    context.exit_solve(outer_solve);
    context.exit_instance_diags(instance);
    context.exit_resolving(resolving_generic);
    context.set_resol_state_of(def, Def::resol_state::resolved);
    def_stack.pop_back();
    return d;
}

DefId DefVisitor::visit_as_transparent(DefId def) noexcept {
    context.promote_mention_state_of(def, Def::mention_state::used);
    return def;
}

DefId DefVisitor::visit_as_dependent(DefId def) {
    if (context.resol_state_of(def) == Def::resol_state::in_progress) {
        // reports the double diagnostic revealing the origin of the circular def
        report_cycle(def);
        // return as to prevent infinite recursion
        return def;
    }
    visit_and_resolve_if_needed(def);
    context.promote_mention_state_of(def, Def::mention_state::used);
    return def;
}

DefId DefVisitor::visit_and_check_for_circular_instantiation(DefId def) {
    if (context.resol_state_of(def) == Def::resol_state::attempting_insantiation) {
        // reports the double diagnostic revealing the origin of the circular def
        report_cycle(def, diag_code::circular_generic_instantiation);
        // return as to prevent infinite recursion
        return def;
    }
    visit_and_resolve_if_needed(def);
    context.promote_mention_state_of(def, Def::mention_state::used);
    return def;
}

DefId DefVisitor::visit_as_independent(DefId def) {
    // no need to check for cycles here since this is an independent def
    return visit_and_resolve_if_needed(def);
}

DefId DefVisitor::visit_as_mutator(DefId def) {
    if (context.resol_state_of(def) == Def::resol_state::in_progress) {
        report_cycle(def);
        return def;
    }
    // mutated
    visit_and_resolve_if_needed(def);
    context.promote_mention_state_of(def, Def::mention_state::mutated);
    return def;
}

static auto parent_is_struct(const Context& context, const Def& def) {
    return def.parent.has_value() ? context.is_struct_def(def.parent.as_id()) : false;
};

static auto parent_is_union(const Context& context, const Def& def) {
    return def.parent.has_value() ? context.is_union_def(def.parent.as_id()) : false;
};

/// also poisons the parent aggregate immediately cuz the member can't be laid out and layout
/// can be needed before the aggregate finishes resolving (i.e. @sizeof(Self) in a later member)
static DiagnosticId diag_member_needs_explicit_type(Context& context, const Def& def,
                                                    Span type_span) {
    context.poison_aggregate(def.parent.as_id());
    if (parent_is_struct(context, def)) {
        return context.emplace_diagnostic_with_message_value(
            type_span, diag_code::should_have_explicit_type, diag_type::error,
            DiagnosticStructMemberSymBeforeMsg{.mem_sid = def.name});
    }
    return context.emplace_diagnostic_with_message_value(
        type_span, diag_code::should_have_explicit_type, diag_type::error,
        DiagnosticSymbolBeforeMessage{.sid = def.name});
}

DefId DefVisitor::resolve_def(DefId did) {

    auto check_to_err_when_compt_is_mut = [&](TypeId tid, const Def& def) {
        if (contains_mut(context, tid) && def.compt) {
            context.emplace_diagnostic(context.type(tid).span,
                                       diag_code::compt_variable_should_be_immutable,
                                       diag_type::error);
        }
        context.report_if_compt_needs_drop(did, tid);
    };

    const ast_stmt* stmt = context.def_ast_node(did);
    ScopeId scope = context.containing_scope(did);
    Span span = context.def(did).span;

    switch (stmt->type) {
    case AST_STMT_VAR_DECL: {
        OptId<TypeId> maybe_tid = TypeResolver{context, *this}.resolve_type(
            span.file_id, scope, stmt->stmt.var_decl.type,
            parent_is_struct(context, context.def(did))
                || parent_is_union(context, context.def(did))); // needs layout info
        if (!maybe_tid.has_value()) {
            goto cleanup;
        }
        Def& def = context.def(did);
        // compt =/= mut guard
        check_to_err_when_compt_is_mut(maybe_tid.as_id(), def);
        if (def.compt) {
            context.emplace_diagnostic_with_message_value(
                def.span, diag_code::a_compt_variable_should_be_explicitly_initialized,
                diag_type::warning, DiagnosticSymbolBeforeMessage{.sid = def.name});
        }
        // error when struct member does not have an explicit type

        const bool type_contains_var = TypeTransformer<TypeContainsVar>{context}(maybe_tid.as_id());
        if (!def.statik && (parent_is_struct(context, def) || parent_is_union(context, def))
            && type_contains_var) {
            diag_member_needs_explicit_type(context, def, context.type(maybe_tid.as_id()).span);
        } else if (type_contains_var) {
            const Type& type = context.type(maybe_tid.as_id());
            context.emplace_diagnostic_with_message_value(
                type.span, diag_code::should_have_explicit_type_since_it_has_no_initializer,
                diag_type::error, DiagnosticSymbolBeforeMessage{def.name});
        }
        const Type& ty = context.type(maybe_tid.as_id());
        if (!def.statik && ty.mut && parent_is_struct(context, def)) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                ty.span,
                diag_code::
                    top_level_mut_on_struct_member_is_ignored_since_instance_mutability_determines_it,
                diag_type::warning));
            dl.link(context.emplace_diagnostic_with_message_value(
                ty.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = context.emplace_type(ty.value, ty.span, false)}));
        }
        def.set_value(DefVariable{
            .type_id = maybe_tid.as_id(),
            // this function emits diagnostics if there's a problem and
            // returns an optional, which is what we need here
            .compt_value
            = (def.abi == abi_lang::c
               || (!def.statik
                   && (parent_is_struct(context, def) || parent_is_union(context, def))))
                  ? OptTombId<ExecId>{}
                  : OptTombId<ExecId>::or_tomb(
                        context.try_default_value_for_type(maybe_tid.as_id(), def.span))

        });
        break;
    }
    case AST_STMT_VAR_INIT_DECL: {
        const auto var_init_decl = stmt->stmt.var_init_decl;
        OptId<TypeId> maybe_tid = TypeResolver{context, *this}.resolve_type(
            span.file_id, scope, var_init_decl.type,
            parent_is_struct(context, context.def(did))
                || parent_is_union(context, context.def(did))); // needs layout info
        if (!maybe_tid.has_value()) {
            goto cleanup; // maybe set a special value to indicate error differently
        }
        if (!context.def(did).compt) {
            maybe_tid = context.var_type_for_init(maybe_tid.as_id(), var_init_decl.rhs);
        }
        const bool type_contains_var = TypeTransformer<TypeContainsVar>{context}(maybe_tid.as_id());

        // compt =/= mut guard
        check_to_err_when_compt_is_mut(maybe_tid.as_id(), context.def(did));

        const auto prior_diag_count = context.diagnostic_count();

        OptId<ExecId> maybe_compt_eid{};

        Def& def = context.def(did);
        const Type& ty = context.type(maybe_tid.as_id());

        if (def.compt && type_contains_var) {
            ComptExprSolver solver{context, *this};
            maybe_compt_eid = solver.solve_expr(span.file_id, scope, stmt->stmt.var_init_decl.rhs,
                                                maybe_tid.as_id());
            if (maybe_compt_eid.empty()) {
                goto cleanup;
            }
            maybe_tid = solver.infer_type_from_exec(maybe_compt_eid.as_id());
            if (maybe_tid.empty()) {
                goto cleanup;
            }
        } else {
            ComptExprSolver solver{context, *this};
            maybe_compt_eid = solver.solve_expr(span.file_id, scope, stmt->stmt.var_init_decl.rhs,
                                                maybe_tid.as_id());
            if (type_contains_var && maybe_compt_eid.has_value()
                && (def.statik
                    || (!parent_is_struct(context, def) && !parent_is_union(context, def)))) {
                if (auto maybe_inferred_tid
                    = solver.infer_type_from_exec(maybe_compt_eid.as_id())) {
                    if (ty.holds<TypeRef>()
                        && !context.type(maybe_inferred_tid.as_id()).holds<TypeRef>()) {
                        maybe_inferred_tid
                            = context.emplace_ref(maybe_inferred_tid.as_id(), false, ty.span);
                    }
                    context.guard_non_assignable_inferred_type(
                        maybe_inferred_tid.as_id(), maybe_tid.as_id(),
                        context.exec(maybe_compt_eid.as_id()).span);
                    maybe_tid
                        = context.with_written_mut(maybe_inferred_tid.as_id(), maybe_tid.as_id());
                }
            }
        }

        if (def.compt && ty.holds<TypeRef>()) {
            auto d0 = context.emplace_diagnostic_with_message_value(
                ty.span, diag_code::compt_declarations_should_not_be_ref_type, diag_type::error,
                DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()});
            auto d1 = context.emplace_diagnostic_with_message_value(
                ty.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = ty.as<TypeRef>().decayed});
            context.link_diagnostic(d0, d1);
        }

        // error when struct or union member does not have an explicit type
        if (!def.statik && (parent_is_struct(context, def) || parent_is_union(context, def))
            && type_contains_var) {
            const Type& type = context.type(maybe_tid.as_id());
            const auto d0 = diag_member_needs_explicit_type(context, context.def(did), type.span);

            // if type is inferable from its compt default value, suggest changing type to said type
            if (maybe_compt_eid.has_value()) {
                OptId<TypeId> maybe_tid
                    = ComptExprSolver{context, *this}.infer_type_from_exec(maybe_compt_eid.as_id());
                if (maybe_tid.has_value()) {
                    auto d1 = context.emplace_diagnostic_with_message_value(
                        type.span, diag_code::replace_with, diag_type::help,
                        DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()});
                    context.link_diagnostic(d0, d1);
                }
            }
        }

        if (!def.statik && ty.mut && parent_is_struct(context, def)) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                ty.span,
                diag_code::
                    top_level_mut_on_struct_member_is_ignored_since_instance_mutability_determines_it,
                diag_type::warning));
            dl.link(context.emplace_diagnostic_with_message_value(
                ty.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = context.emplace_type(ty.value, ty.span, false)}));
        }

        def.set_value(DefVariable{.type_id = maybe_tid.as_id(),
                                  .compt_value = OptTombId<ExecId>::or_tomb(maybe_compt_eid)});

        // if something about the most recent diagnostics involved not being resovable at
        // compile-time
        if (!maybe_compt_eid.has_value()) {
            if (!context.def(did).compt && var_init_decl.rhs->type != AST_EXPR_STATIC_ASSERT
                && var_init_decl.rhs->type != AST_EXPR_ASSERT
                && context.last_diagnostic_chain_contains(diag_code::cannot_resolve_at_compt)) {
                const auto d = context.emplace_diagnostic(
                    Span{context, context.def(did).span.file_id, stmt->stmt.var_init_decl.rhs},
                    diag_code::all_runtime_glob_and_mem_vars_need_compt_init, diag_type::note,
                    DiagnosticDontDisplayFile{});
                if (context.diagnostic_count() > prior_diag_count) {
                    context.force_link_diagnostic(d);
                }
            }
            goto cleanup;
        }
        break;
    }
    case AST_STMT_STRUCT_DEF: {
        auto strct = stmt->stmt.struct_decl;
        // delay resolution/instantiation until specialization
        if (context.def(did).generic) {
            const auto maybe_generic_params = resolve_generic_params(
                context.def(did).span.file_id, context.containing_scope(did), strct.generic_params);
            if (!maybe_generic_params.has_value()) {
                goto cleanup;
            }
            context.def(did).set_value(DefGenericStruct{
                .generics_args_to_concrete_defs_map = context.make_generic_args_map_and_get_id(),
                .generic_params = maybe_generic_params.value()});

            const auto maybe_deduction_guide = context.try_deduction_guide_for_struct(
                &stmt->stmt.struct_decl, maybe_generic_params.value());
            if (maybe_deduction_guide.has_value()) {
                context.register_deduction_guide_for_def(did, maybe_deduction_guide.as_id());
            }

            goto cleanup;
        }
        // a template's member struct only resolves within instances, where outer params exist
        if (context.def_has_unspecialed_generic_parent(did)) {
            goto cleanup;
        }

        const auto maybe_generic_args = context.search_for_gen_args_for_def(did);
        ScopeId structs_scope = context.scope_for_def(did);
        const TypeId self_tid = context.emplace_type(
            TypeStruct{
                .def_id = did,
                .gen_args_slice = maybe_generic_args,
            },
            Span::generated(), false);
        context.register_generated_deftype(
            structs_scope, context.symbol_id<"Self">(), self_tid, did,
            Span{context, context.def(did).span.file_id, strct.name});
        // ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

        // register contracts before members so they can rely on them
        const auto [contracts, contract_spans_begin]
            = supply_and_get_contracts_for_struct(structs_scope, did, strct.contracts);
        check_requires(did, structs_scope, strct.requires_clause);

        IdSlice<DefId> ordered_defs = context.ordered_defs_for(did);
        // visit each orderer member (variable), since the struct is actually dependent on those
        // defs
        bool poisoned = false;
        for (auto didx = ordered_defs.begin(); didx != ordered_defs.end(); didx++) {
            visit_as_dependent(context.def_id(didx));
            Def& def = context.def(didx);
            if (def.holds<DefVariable>()) {
                def.as<DefVariable>().allow_needless_mut = true; // since the is handled seperately
                poisoned |= !def.statik
                            && context.type_is_poisoned_aggregate(def.as<DefVariable>().type_id);
            } else {
                poisoned |= !def.statik;
            }
        }
        if (poisoned) {
            context.poison_aggregate(did);
        }
        // set before contract satisfaction so it's available during it
        context.def(did).set_value(DefStruct{
            .scope = structs_scope,
            .ordered_members = ordered_defs,
            .contracts = contracts,
            .contract_spans_begin = contract_spans_begin,
            .original = context.original_generic_def(did),
            .maybe_generic_args = maybe_generic_args,
        });

        if (context.requires_unmet(did)) {
            break; // the rest would only cascade
        }
        // record each static member/sub-def to ensure it eventually gets lowered. Avoid lowering it
        // now because that could lead to unnecessary circular def issues
        const auto static_defs = context.static_defs_for(did);
        for (auto didx = static_defs.begin(); didx != static_defs.end(); ++didx) {
            context.record_static_struct_member_def(context.def_id(didx));
        }

        try_satisfy_contracts(did, structs_scope, self_tid, contracts);

        break;
    }
    case AST_STMT_CONTRACT_IMPL: {
        resolve_contract_impl(did, stmt->stmt.contract_impl);
        break;
    }
    case AST_STMT_USE: {
        resolve_use_stmt(context.def(did).span.file_id, scope, stmt);
        break;
    }
    case AST_STMT_DEFTYPE: {
        if (!stmt->stmt.deftype.aliased_type_expr) {
            context.def(did).set_value(
                DefDeftype{.type = context.type_for_var(false), .associated = true});
            break;
        }
        if (stmt->stmt.deftype.aliased_type_expr->type != AST_EXPR_TYPE) {
            goto cleanup; // already malformed during parsing
        }
        OptId<TypeId> maybe_tid = TypeResolver{context, *this}.resolve_type(
            span.file_id, scope, stmt->stmt.deftype.aliased_type_expr->expr.type_expr.type);
        if (!maybe_tid.has_value()) {
            goto cleanup;
        }

        if (const Type& ty = context.type(maybe_tid.as_id()); ty.mut) {
            context.report_deftype_to_mut_type(maybe_tid.as_id());
        }

        context.def(did).set_value(DefDeftype{.type = maybe_tid.as_id()});

        break;
    }
    case AST_STMT_FN_PROTOTYPE: {
        const ast_stmt_fn_decl fn_decl = *stmt->stmt.fn_prototype;
        if (fn_decl.is_generic && context.def(did).abi == abi_lang::c) {
            context.def(did).set_value(DefMalformed{}); // already diagnosed
            break;
        }
        const auto fid = context.def(did).span.file_id;

        OptId<TypeId> maybe_self_type = context.self_type_for_fn(scope, &fn_decl);
        DefFunction::ParamResolResult params_res
            = resolve_params(fid, scope, did, fn_decl.params, maybe_self_type);

        auto params = params_res.params;

        llvm::SmallVector<TypeId> type_vec{};

        const bool func_is_runtime = !context.def(did).compt;

        const Def& def = context.def(did);

        // contract packs match an implementor's expanded params, so store the tuple's members
        const HirSize self_offset = maybe_self_type.has_value() ? 1 : 0;
        HirSize param_idx = 0;
        for (auto didx = params.begin(); didx != params.end(); didx++, param_idx++) {
            Def& param_def = context.def(didx);
            assert(param_def.holds<DefVariable>());

            // guard run-time func with `var` typed params
            if (func_is_runtime && !parent_is_contract(def)
                && TypeTransformer<TypeContainsVar>{context}(param_def.as<DefVariable>().type_id)) {
                const Span ty_span = context.type(param_def.as<DefVariable>().type_id).span;
                auto d0 = context.emplace_diagnostic(
                    ty_span, diag_code::type_deduction_not_legal_here, diag_type::error);
                auto d1 = context.emplace_diagnostic(
                    param_def.span, diag_code::non_compt_function_params_must_have_explicit_types,
                    diag_type::note);
                context.link_diagnostic(d0, d1);
            }
            context.promote_mention_state_of(context.def_id(didx), Def::mention_state::used);
            param_def.as<DefVariable>().allow_needless_mut = true;
            const TypeId param_tid = param_def.as<DefVariable>().type_id;
            const Type& pack_ty = context.type(context.try_decay(param_tid));
            if (param_idx >= self_offset && fn_decl.params.start[param_idx - self_offset]->pack
                && pack_ty.holds<TypeStruct>() && pack_ty.as<TypeStruct>().anonymous) {
                for (const auto member_didx :
                     context.def(pack_ty.as<TypeStruct>().def_id).as<DefStruct>().ordered_members) {
                    type_vec.push_back(context.def(member_didx).as<DefVariable>().type_id);
                }
                continue;
            }
            type_vec.push_back(param_tid);
        }

        auto param_types = context.freeze_id_vec(type_vec);

        const auto prior_error_cnt = context.error_count();
        auto return_tid
            = fn_decl.return_type
                  ? TypeResolver{context, *this}.resolve_type(fid, scope, fn_decl.return_type)
                  : std::nullopt;
        const bool poisoned = params_res.poisoned
                              || (return_tid.empty() && context.error_count() > prior_error_cnt);

        if (return_tid.has_value() && !parent_is_contract(def)) {
            context.report_invalid_return_type(return_tid, !func_is_runtime);
            if (return_tid.has_value()) {
                context.report_if_invalid_in_c_abi(*this, did, return_tid.as_id());
            }
        } else if (return_tid.has_value() && context.type(return_tid.as_id()).holds<TypeBuiltin>()
                   && context.type(return_tid.as_id()).as<TypeBuiltin>().type
                          == builtin_type::voidd) {
            return_tid = {}; // like other functions, `-> void` means no return type
        }

        if (parent_is_contract(def)) {
            context.def(did).set_value(
                DefFunctionPrototype{.params = params,
                                     .param_types = param_types,
                                     .return_type = return_tid,
                                     .takes_self = maybe_self_type.has_value(),
                                     .discardable = fn_decl.discardable,
                                     .poisoned = poisoned});
        } else {
            context.def(did).set_value(
                DefFunction{.params = params,
                            .param_types = param_types,
                            .return_type = return_tid,
                            .body = {},
                            .maybe_generic_args = {},
                            .discardable = fn_decl.discardable,
                            .takes_self = maybe_self_type.has_value(),
                            .variadic = fn_decl.variadic && def.abi == abi_lang::c});
        }
        if (fn_decl.variadic && (def.abi != abi_lang::c || parent_is_contract(def))) {
            context.emplace_diagnostic(Span{context, fid, fn_decl.variadic},
                                       diag_code::only_bodiless_extern_c_functions_can_be_variadic,
                                       diag_type::error);
        }

        break;
    }
    case AST_STMT_FN_DECL: {
        const ast_stmt_fn_decl fn_decl = *stmt->stmt.fn_decl;
        const auto fid = context.def(did).span.file_id;
        const Def& def = context.def(did);

        if (fn_decl.variadic) {
            context.emplace_diagnostic(Span{context, fid, fn_decl.variadic},
                                       diag_code::only_bodiless_extern_c_functions_can_be_variadic,
                                       diag_type::error);
        }

        if (def.compt && fn_decl.is_mut) {
            Span span = Span::find_between_tokens(context, fid, fn_decl.kw, fn_decl.name.start[0]);
            auto d0 = context.emplace_diagnostic(
                span, diag_code::compt_mut_methods_are_not_permitted, diag_type::error);
            auto d1 = context.emplace_diagnostic(
                span, diag_code::compt_expression_functions_can_only_act_on_immut_vals,
                diag_type::note, DiagnosticInfoNoPreview{});
            auto d2 = context.emplace_diagnostic_with_message_value(
                span, diag_code::remove, diag_type::help,
                DiagnosticSymbolAfterMessage{context.symbol_id(span)});
            context.link_diagnostic(d0, d1);
            context.link_diagnostic(d1, d2);
        }
        if (def.compt && !fn_decl.only_expr) {
            Span span{context, fid, fn_decl.block_stmt->first};
            auto d0 = context.emplace_diagnostic(
                span, diag_code::compt_function_does_not_yield_a_pure_expr, diag_type::error);
            auto d1 = context.emplace_diagnostic_with_message_value(
                span, diag_code::declare_using_pure_expression_syntax_replacing_body_with,
                diag_type::help,
                DiagnosticSymbolAfterMessage{.sid = context.symbol_id<"=> (Expression)">()});
            context.link_diagnostic(d0, d1);
        }

        if (def.generic) {
            // basically: if this is a generic function but the parent is also generic
            // (non-concrete) then this version can never be instantiatied since this parent is a
            // non-initianted generic
            if (def.parent.has_value() && context.def(def.parent.as_id()).generic) {
                goto cleanup;
            }
            const auto maybe_generic_params
                = resolve_generic_params(context.def(did).span.file_id,
                                         context.containing_scope(did), fn_decl.generic_params);
            if (!maybe_generic_params.has_value()) {
                goto cleanup;
            }
            context.def(did).set_value(DefGenericFunction{
                .generics_args_to_concrete_defs_map = context.make_generic_args_map_and_get_id(),
                .generic_params = maybe_generic_params.value(),
                .param_cnt = static_cast<HirSize>(fn_decl.params.len)});

            // try to make a deduction guide (consider lazy init later on)
            const auto maybe_deduction_guide = context.try_deduction_guide_for_function(
                stmt->stmt.fn_decl, maybe_generic_params.value());
            if (maybe_deduction_guide.has_value()) {
                // std::cout << "made deduction guide\n";
                context.register_deduction_guide_for_def(did, maybe_deduction_guide.as_id());
            }
            // else {
            //    std::cout << "couldn't make deduction guide\n";
            // }
            goto cleanup;
        }

        OptId<TypeId> maybe_self_type = context.self_type_for_fn(scope, &fn_decl);

        bool takes_self = maybe_self_type.has_value();

        scope = context.scope_for_def(did);

        DefFunction::ParamResolResult params_res
            = resolve_params(fid, scope, did, fn_decl.params, maybe_self_type);

        auto params = params_res.params;

        llvm::SmallVector<TypeId> type_vec{};

        const bool func_is_runtime = !context.def(did).compt;

        for (auto didx = params.begin(); didx != params.end(); didx++) {
            Def& param_def = context.def(didx);
            assert(param_def.holds<DefVariable>());

            if (didx == params.begin() && !takes_self && parent_is_struct(context, context.def(did))
                && context.type_matches_struct_def(param_def.as<DefVariable>().type_id,
                                                   context.def(did).parent.as_id())) {
                takes_self = true;
            }

            // guard run-time func with `var` typed params
            if (func_is_runtime
                && TypeTransformer<TypeContainsVar>{context}(param_def.as<DefVariable>().type_id)) {
                const Span ty_span = context.type(param_def.as<DefVariable>().type_id).span;
                auto d0 = context.emplace_diagnostic(
                    ty_span, diag_code::type_deduction_not_legal_here, diag_type::error);
                auto d1 = context.emplace_diagnostic(
                    param_def.span, diag_code::non_compt_function_params_must_have_explicit_types,
                    diag_type::note);
                auto d2 = context.emplace_diagnostic(
                    ty_span, diag_code::use_a_generic_function_parameter_and_specify_it_as_a_type,
                    diag_type::help);
                context.link_diagnostic(d0, d1);
                context.link_diagnostic(d1, d2);
            }
            if (def.compt) {
                context.promote_mention_state_of(context.def_id(didx), Def::mention_state::used);
            }
            param_def.as<DefVariable>().allow_needless_mut = true;
            type_vec.push_back(param_def.as<DefVariable>().type_id);
        }

        const IdSlice<TypeId> param_types = context.freeze_id_vec(type_vec);

        const auto prior_error_cnt = context.error_count();
        OptId<TypeId> return_tid
            = fn_decl.return_type
                  ? TypeResolver{context, *this}.resolve_type(fid, scope, fn_decl.return_type)
                  : std::nullopt;
        const bool poisoned = params_res.poisoned
                              || (return_tid.empty() && context.error_count() > prior_error_cnt);
        if (return_tid.has_value()) {
            context.report_invalid_return_type(return_tid, !func_is_runtime);
            if (return_tid.has_value()) {
                context.report_if_invalid_in_c_abi(*this, did, return_tid.as_id());
            }
        }

        const auto maybe_generic_args = context.search_for_gen_args_for_def(did);

        const bool unmet = requires_unmet(fid, scope, fn_decl.requires_clause.cond);
        const auto unmet_msg
            = unmet ? solve_requires_msg(fid, scope, fn_decl.requires_clause) : OptId<SymbolId>{};

        context.def(did).set_value(DefFunction{.params = params,
                                               .param_types = param_types,
                                               .return_type = return_tid,
                                               .body = std::nullopt,
                                               .original = context.original_generic_def(did),
                                               .maybe_generic_args = maybe_generic_args,
                                               .discardable = fn_decl.discardable,
                                               .takes_self = takes_self,
                                               .posioned = poisoned,
                                               .requires_unmet = unmet,
                                               .requires_msg = unmet_msg});

        if (!def.compt || (def.compt && !fn_decl.only_expr)) {
            context.set_resol_state_of(did, Def::resol_state::resolved);
            if (unmet || context.parent_requires_unmet(did)) {
                for (auto didx = params.begin(); didx != params.end(); ++didx) {
                    context.promote_mention_state_of(context.def_id(didx),
                                                     Def::mention_state::used);
                }
            } else {
                resolve_fn_body(fid, did);
            }
        }

        break;
    }
    case AST_STMT_CONTRACT_DEF: {
        // delay resolution/instantiation until specialization
        if (context.def(did).generic) {
            const auto maybe_generic_params = resolve_generic_params(
                context.def(did).span.file_id, context.containing_scope(did),
                stmt->stmt.contract_decl.generic_params);
            if (!maybe_generic_params.has_value()) {
                goto cleanup;
            }
            context.def(did).set_value(DefGenericContract{
                .generics_args_to_concrete_defs_map = context.make_generic_args_map_and_get_id(),
                .generic_params = maybe_generic_params.value()});
            goto cleanup;
        }

        ScopeId contract_scope = context.scope_for_def(did);
        context.register_generated_deftype(
            contract_scope, context.symbol_id<"Self">(), context.type_for_var(false), did,
            Span{context, context.def(did).span.file_id, stmt->stmt.contract_decl.name});
        IdSlice<DefId> ordered_defs = context.ordered_defs_for(did);
        llvm::SmallVector<DefId> fns{};
        llvm::SmallVector<DefId> associated_types{};
        for (auto didx = ordered_defs.begin(); didx != ordered_defs.end(); ++didx) {
            const DefId member_did = visit_as_transparent(context.def_id(didx));
            const ast_stmt_t* member_node = context.def_ast_node(member_did);
            if (member_node->type != AST_STMT_DEFTYPE) {
                fns.push_back(member_did);
            } else if (!member_node->stmt.deftype.aliased_type_expr) {
                associated_types.push_back(visit_and_resolve_if_needed(member_did));
            }
        }
        const auto maybe_generic_args = context.try_gen_args_for_def(did);
        context.def(did).set_value(
            DefContract{.funcs = context.freeze_id_vec(fns),
                        .associated_types = context.freeze_id_vec(associated_types),
                        .scope = contract_scope,
                        .original = context.original_generic_def(did),
                        .maybe_generic_args = maybe_generic_args});
        break;
    }
    case AST_STMT_UNION_DEF: {
        // visit children
        auto members = context.ordered_defs_for(did);
        for (auto didx = members.begin(); didx != members.end(); didx++) {
            visit_as_dependent(context.def_id(didx));
        }
        context.def(did).set_value(
            DefUnion{.scope = context.scope_for_def(did), .ordered_members = members});
        if (llvm::any_of(members, [this](const auto didx) {
                const Def& member = context.def(context.def_id(didx));
                return !member.statik && member.holds<DefVariable>()
                       && context.type_is_poisoned_aggregate(member.as<DefVariable>().type_id);
            })) {
            context.poison_aggregate(did);
        }
        for (const auto didx : members) {
            const Def& member = context.def(context.def_id(didx));
            if (member.holds<DefVariable>() && !member.statik
                && !context.type_is_copyable(member.as<DefVariable>().type_id)) {
                context.emplace_diagnostic(
                    member.span,
                    diag_code::union_members_cannot_be_of_a_type_that_needs_destruction,
                    diag_type::error);
                if (const auto maybe_did
                    = context.try_def_for_type(member.as<DefVariable>().type_id)) {
                    const Def& def = context.def(maybe_did.as_id());
                    context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                        context.name_span_for_def(maybe_did.as_id()), diag_code::declared_here,
                        diag_type::note, DiagnosticSymbolBeforeMessage{.sid = def.name}));
                }
            }
        }

        break;
    }
    case AST_STMT_VARIANT_DEF: {

        if (context.def(did).generic) {
            const auto maybe_generic_params = resolve_generic_params(
                context.def(did).span.file_id, context.containing_scope(did),
                stmt->stmt.variant_decl.generic_params);
            if (!maybe_generic_params.has_value()) {
                goto cleanup;
            }
            context.def(did).set_value(DefGenericVariant{
                .generics_args_to_concrete_defs_map = context.make_generic_args_map_and_get_id(),
                .generic_params = maybe_generic_params.value()});
            goto cleanup;
        }
        // like structs, a template's member variant only resolves within instances
        if (context.def_has_unspecialed_generic_parent(did)) {
            goto cleanup;
        }
        const auto maybe_generic_args = context.search_for_gen_args_for_def(did);

        const auto variants_scope = context.scope_for_def(did);

        const TypeId self_tid
            = context.emplace_type(TypeVariant{.def_id = did,
                                               .gen_args_slice = maybe_generic_args,
                                               .generic = maybe_generic_args.has_value()},
                                   Span::generated(), false);
        const Span name_span{context, context.def(did).span.file_id, stmt->stmt.variant_decl.name};
        context.register_generated_deftype(variants_scope, context.symbol_id<"Self">(), self_tid,
                                           did, name_span);
        check_requires(did, variants_scope, stmt->stmt.variant_decl.requires_clause);

        auto members = context.ordered_defs_for(did);
        for (auto didx = members.begin(); didx != members.end(); didx++) {
            visit_as_dependent(context.def_id(didx));
        }

        // make the variant visible without generic args inside it's own scope (helpful for
        // matching)
        if (maybe_generic_args.has_value()) {
            context.register_generated_deftype(variants_scope, context.def(did).name, self_tid, did,
                                               name_span);
        }

        context.def(did).set_value(DefVariant{
            .scope = variants_scope,
            .ordered_members = members,
            .original = context.original_generic_def(did),
            .maybe_generic_args = maybe_generic_args,
        });
        // a variation holds a poisoned aggregate by value
        const auto holds_poisoned = [this](IdSlice<DefId> fields) {
            return llvm::any_of(fields, [this](const auto field_didx) {
                const auto maybe_field
                    = context.def(context.def_id(field_didx)).template try_as<DefVariantField>();
                return maybe_field
                       && llvm::any_of(maybe_field.value().members, [this](const auto didx) {
                              const Def& member = context.def(context.def_id(didx));
                              return member.holds<DefVariable>()
                                     && context.type_is_poisoned_aggregate(
                                         member.as<DefVariable>().type_id);
                          });
            });
        };
        if (holds_poisoned(members)) {
            context.poison_aggregate(did);
        }

        break;
    }
    case AST_STMT_VARIANT_FIELD_DECL: {
        const ast_stmt_variant_field_decl_t vf = stmt->stmt.variant_field_decl;
        const ast_slice_of_params_t params = vf.params;

        llvm::SmallVector<DefId> param_vec;

        for (size_t i = 0; i != params.len; i++) {
            const ast_param_t* param = params.start[i];
            if (!param->valid) {
                continue;
            }
            const auto fid = context.def(did).span.file_id;
            const auto maybe_tid = TypeResolver{context, *this}.resolve_type(
                fid, scope, param->type, true); // do need layout info
            if (maybe_tid.empty()) {
                continue;
            }
            const auto tid = maybe_tid.as_id();
            if (TypeTransformer<TypeContainsVar>{context}(tid)) {
                context.emplace_diagnostic(context.type(tid).span,
                                           diag_code::should_have_explicit_type, diag_type::error);
                context.poison_aggregate(context.def(did).parent.as_id()); // can't be laid out
            }
            // unnamed members are named by their index, i.e. `Some(T)` -> `0`
            const SymbolId param_sid = param->name ? context.symbol_id(param->name)
                                                   : context.symbol_id(std::to_string(i));
            const auto param_did = context.register_def(
                param_sid, Span{context, fid, param->first, param->last},
                context.def(did).parent.as_id(), DefVariable{.type_id = tid}, stmt);
            context.def(param_did).top_level = true; // ensure this is true
            param_vec.push_back(param_did);
        }

        IdSlice<DefId> members = context.freeze_id_vec(param_vec);

        if (vf.implicit && params.len != 1) {
            context.emplace_diagnostic(context.def(did).span,
                                       diag_code::implicit_variant_field_must_have_one_member,
                                       diag_type::error);
        }
        context.def(did).set_value(DefVariantField{.scope = context.scope_for_def(did),
                                                   .members = members,
                                                   .implicit = vf.implicit && members.len() == 1});
        break;
    }

        // the rest are not possible (already handled)/shouldn't be resolved at top level
    case AST_STMT_FILE:
    case AST_STMT_EXTERN_BLOCK:
    case AST_STMT_EXPORT_BLOCK:
    case AST_STMT_MODULE:
    case AST_STMT_VISIBILITY_MODIFIER:
    case AST_STMT_COMPT_MODIFIER:
    case AST_STMT_STATIC_MODIFIER:
    case AST_STMT_IMPORT:
    case AST_STMT_BLOCK:
    case AST_STMT_EXPR:
    case AST_STMT_EMPTY:
    case AST_STMT_BREAK:
    case AST_STMT_IF:
    case AST_STMT_ELSE:
    case AST_STMT_WHILE:
    case AST_STMT_FOR:
    case AST_STMT_FOR_IN:
    case AST_STMT_RETURN:
    case AST_STMT_CONTINUE:
    case AST_STMT_YIELD:
    case AST_STMT_ALIGNAS_MODIFIER:
    case AST_STMT_MAYBE_ZERO_SIZED_MODIFIER:
    case AST_STMT_INVALID:
        break;
    }
cleanup:
    // context.relinquish_temp_scopes(); // don't do this since there's no way to know if it's safe
    // currently
    return did;
}

void DefVisitor::report_cycle(DefId culprit, diag_code code) {
    // culprit is the origin, but accomplice has just referred to the culprit
    assert(!def_stack.empty());
    DefId accomplice = def_stack[def_stack.size() - 1];

    DiagnosticId accomplice_diag = context.emplace_diagnostic(
        context.make_top_level_def_name_span(accomplice), code, diag_type::error);

    DiagnosticId prev_diag = accomplice_diag;

    // right away, since a member may ask for the layout of an aggregate that's still resolving
    for (const DefId did :
         std::ranges::subrange(std::ranges::find(def_stack, culprit), def_stack.end())) {
        context.poison_aggregate(did);
    }

    for (auto it = def_stack.rbegin(); it != def_stack.rend(); it++) {
        DefId d = *it;
        if (d != culprit && it != def_stack.rbegin()) {
            DiagnosticId curr_diag = context.emplace_diagnostic(
                context.make_top_level_def_name_span(d), diag_code::circular_definition_passes_thru,
                diag_type::note);
            // set correlation inside of context
            context.link_diagnostic(prev_diag, curr_diag);
            // cycle
            prev_diag = curr_diag;

        } else /* is culprit */ {
            DiagnosticId culprit_diag = context.emplace_diagnostic(
                context.make_top_level_def_name_span(culprit),
                diag_code::circular_definition_origin, diag_type::note);
            // set correlation inside of context
            context.link_diagnostic(prev_diag, culprit_diag);
            // found, so return out of here
            return;
        }
    }
    // unreachable since we *should* find the culprit in the def_stack
    assert(false && "failed to find culprit defintion when reporting a circular defintion");
}

OptId<DefId> DefVisitor::resolve_param(FileId fid, ScopeId scope, const ast_param_t* param) {

    if (!param->valid) {
        return std::nullopt;
    }

    Span span{context, fid, param->first, param->last};

    auto maybe_tid = TypeResolver{context, *this}.resolve_type(fid, scope, param->type);

    if (maybe_tid.empty()) {
        return std::nullopt;
    }

    auto tid = maybe_tid.as_id();

    SymbolId name = context.symbol_id(param->name);

    return resolve_param(tid, name, span);
}

bool DefVisitor::parent_is_contract(const Def& def) {
    return def.parent.has_value()
           && context.def(visit_and_resolve_if_needed(def.parent.as_id())).holds<DefContract>();
}

OptId<DefId> DefVisitor::resolve_param(TypeId tid, SymbolId name, Span span) {
    return context.register_def(name, span, {}, DefVariable{.type_id = tid});
}

[[nodiscard]] DefFunction::ParamResolResult
DefVisitor::resolve_params(FileId fid, ScopeId scope, DefId func_def,
                           const ast_slice_of_params_t params, OptId<TypeId> self_type) {

    llvm::SmallVector<DefId> vec;

    auto freeze_params = [this, &vec](bool poisoned) {
        return DefFunction::ParamResolResult{.params = context.freeze_id_vec(vec),
                                             .poisoned = poisoned};
    };

    if (self_type.has_value()) {
        const auto* fn_node = context.def_ast_node(func_def);
        assert(fn_node->type == AST_STMT_FN_DECL || fn_node->type == AST_STMT_FN_PROTOTYPE);
        auto hopefully_self_param = resolve_param(self_type.as_id(), context.symbol_id<"self">(),
                                                  Span{context, fid, fn_node->stmt.fn_decl->kw});
        if (hopefully_self_param.empty()) {
            return freeze_params(true); // poisoned
        }
        vec.push_back(hopefully_self_param.as_id());
    }

    for (HirSize i = 0; i < params.len; i++) {
        const ast_param_t* param = params.start[i];
        OptId<DefId> maybe_param = resolve_param(fid, scope, param);
        if (maybe_param.empty()) {
            return freeze_params(true); // poisoned
        }
        vec.push_back(maybe_param.as_id());
        if (param->pack) {
            const Span span{context, fid, param->first, param->last};
            const ast_stmt_t* fn_node = context.def_ast_node(func_def);
            const Type& pack_ty = context.type(
                context.try_decay(context.def(maybe_param.as_id()).as<DefVariable>().type_id));
            if (((!fn_node || fn_node->type != AST_STMT_FN_DECL)
                 && !parent_is_contract(context.def(func_def)))
                || context.def(func_def).abi == abi_lang::c) {
                context.emplace_diagnostic(
                    span, diag_code::pack_params_are_not_allowed_in_prototypes_or_c_functions,
                    diag_type::error);
            } else if (!pack_ty.holds<TypeStruct>() || !pack_ty.as<TypeStruct>().anonymous) {
                context.emplace_diagnostic(span, diag_code::pack_param_must_have_a_tuple_type,
                                           diag_type::error);
                return freeze_params(true); // poisoned
            }
        }
        context.report_if_invalid_in_c_abi(
            *this, func_def, context.def(maybe_param.as_id()).as<DefVariable>().type_id);
    }

    return freeze_params(false); // not poisoned
}

void DefVisitor::resolve_fn_body(FileId fid, DefId func_did) {
    const ast_stmt_t* fn_stmt = context.def_ast_node(func_did);
    assert(fn_stmt->type == AST_STMT_FN_DECL);
    if (fn_stmt->stmt.fn_decl->only_expr) {
        resolve_fn_body_expr(fid, func_did);
    } else {
        resolve_fn_body_block(fid, func_did);
    }
}

void DefVisitor::insert_param(DefId func_did, ScopeId func_scope, DefId param_did) {
    const Def& param = context.def(param_did);
    if (!context.param_binds_generic(func_did, param.name)) {
        context.insert_variable(func_scope, param.name, param_did);
        return;
    }
    context.promote_mention_state_of(param_did, Def::mention_state::used);
    const OptId<DefId> maybe_gen = context.look_up_variable(func_scope, param.name);
    if (maybe_gen.empty() || !context.def(maybe_gen.as_id()).holds<DefVariable>()) {
        return;
    }
    const TypeId param_tid = param.as<DefVariable>().type_id;
    const TypeId gen_tid = context.def(maybe_gen.as_id()).as<DefVariable>().type_id;
    if (!context.equivalent_type(context.try_decay(param_tid), context.try_decay(gen_tid))) {
        context.emplace_diagnostic_with_message_value(
            param.span, diag_code::param_binding_generic_expected_type, diag_type::error,
            DiagnosticTyButGot{.expected_tid = gen_tid, .got_tid = param_tid});
    }
}

void DefVisitor::resolve_fn_body_expr(FileId fid, DefId func_did) {
    const ast_stmt_t* fn_stmt = context.def_ast_node(func_did);
    assert(fn_stmt->type == AST_STMT_FN_DECL);
    assert(fn_stmt->stmt.fn_decl->only_expr);

    ast_expr_t* expr = fn_stmt->stmt.fn_decl->expr;

    Span span{context, fid, expr};

    ScopeId func_scope = context.scope_for_def(func_did);

    LexicalCtx lctx{.scope = func_scope, .map = context.make_persistent_move_map({})};

    // puts the params inside the function's uppermost scope
    for (const auto param_didx : context.def(func_did).as<DefFunction>().params) {
        insert_param(func_did, func_scope, context.def_id(param_didx));
    }

    RuntimeSolver solver{context, *this, func_did};

    const auto return_tid = context.def(func_did).as<DefFunction>().return_type;

    solver.set_return_type(return_tid);
    solver.set_params(context.def(func_did).as<DefFunction>().params);

    const auto maybe_returnee_eid = solver.solve_expr(fid, lctx, expr, return_tid);

    if (!maybe_returnee_eid) {
        return;
    }

    solver.ban_returning_ref_to_local(maybe_returnee_eid.as_id());

    const ExecId body_eid = solver.finish_fn_expr_body(maybe_returnee_eid.as_id(), lctx, span);
    context.def(func_did).as<DefFunction>().body = body_eid;

    context.def(func_did).as<DefFunction>().locals = context.freeze_id_vec(solver.get_locals());
}

void DefVisitor::resolve_fn_body_block(FileId fid, DefId func_did) {
    const ast_stmt_t* fn_stmt = context.def_ast_node(func_did);
    assert(fn_stmt->type == AST_STMT_FN_DECL);
    assert(!fn_stmt->stmt.fn_decl->only_expr); // this has a block body (so it's not only expr)
    DefFunction& func = context.def(func_did).as<DefFunction>();
    const ScopeId func_scope = context.scope_for_def(func_did);

    // puts the params inside the function's uppermost scope
    for (const auto param_didx : func.params) {
        insert_param(func_did, func_scope, context.def_id(param_didx));
    }

    RuntimeSolver solver{context, *this, func_did};

    solver.set_return_type(func.return_type);
    solver.set_params(func.params);

    // this body will now be a deeper scope, so params live in a parent scope to the all remaining
    // defs inside the function body
    const LexicalCtx lctx{.scope = func_scope, .map = context.make_persistent_move_map()};
    const auto body = solver.solve_block(fid, lctx, fn_stmt->stmt.fn_decl->block_stmt,
                                         /*require_return=*/func.return_type.has_value());
    const auto finished_body
        = body.has_value() ? OptId<ExecId>{solver.finish_fn_body(body.as_id(), lctx)} : body;

    // reaccess func because the reference could have been invalidated when solving the block
    DefFunction& solved_func = context.def(func_did).as<DefFunction>();
    solved_func.body = finished_body;
    solved_func.locals = context.freeze_id_vec(solver.get_locals());
}

OptId<DefId> DefVisitor::try_instance_for_contract_fn(DefId generic_fn_did, DefId ct_func_did,
                                                      Span request_span) {
    if (!context.def(generic_fn_did).holds<DefGenericFunction>()
        || !context.def(ct_func_did).holds<DefFunctionPrototype>()) {
        return {};
    }
    const auto maybe_guide = context.deduction_guide_for_def(generic_fn_did);
    if (maybe_guide.empty()) {
        return {};
    }
    const DefFunctionPrototype& ct_func = context.def(ct_func_did).as<DefFunctionPrototype>();
    llvm::SmallVector<OptId<TypeId>> tids_by_param{};
    for (HirSize i = ct_func.takes_self ? 1 : 0; i < ct_func.param_types.len(); ++i) {
        tids_by_param.push_back(context.type_id(ct_func.param_types.get(i)));
    }
    const auto maybe_gen_args
        = try_generic_args_from_deduction_guide(context, *this, maybe_guide.as_id(), tids_by_param);
    if (maybe_gen_args.empty()) {
        return {};
    }
    return context.try_generic_instantiation(*this, generic_fn_did, maybe_gen_args.as_id(),
                                             request_span);
}

[[nodiscard]] static bool signature_is_poisoned(const Def& def) {
    return (def.holds<DefFunctionPrototype>() && def.as<DefFunctionPrototype>().poisoned)
           || (def.holds<DefFunction>() && def.as<DefFunction>().poisoned());
}

bool DefVisitor::try_satisfy_contract(DefId owner_did, ScopeId scope, TypeId self_tid,
                                      DefId contract_did, bool diag, bool gaining) {

    const Def owner_def = context.def(owner_did);
    const bool owner_is_struct = context.is_struct_def(owner_did);
    const SymbolId owner_name
        = owner_is_struct ? owner_def.name
                          : context.symbol_id(type_to_string_without_muts(context, self_tid));
    const Def contract_def = context.def(contract_did);
    assert(contract_def.holds<DefContract>());
    DefContract contract = contract_def.as<DefContract>();
    Span contract_request_span = context.name_span_for_def(owner_did);
    if (const ast_stmt_t* owner_node = context.def_ast_node(owner_did);
        owner_node && contract.maybe_generic_args.has_value()) {
        const Span clause_span = context.span_for_gen_args(contract.maybe_generic_args.as_id());
        if (clause_span.contained_in(
                Span{context, owner_def.span.file_id, owner_node->first, owner_node->last})) {
            contract_request_span = clause_span;
        }
    }

    DiagLinker dlinker{context};

    bool cooked = false;

    struct AssocBinding {
        DefId assoc;
        TypeId tid;
        bool named;
    };
    llvm::SmallVector<AssocBinding> bindings{};
    for (auto didx = contract.associated_types.begin(); didx != contract.associated_types.end();
         ++didx) {
        const DefId assoc_did = context.def_id(didx);
        const auto named = context.look_up_local_type(scope, context.def(assoc_did).name);
        // skip generated deftypes (e.g. generic params)
        if (named.empty() || !context.def_ast_node(named.as_id())) {
            continue;
        }
        const auto named_tid
            = try_type_for_type_def(context, visit_and_resolve_if_needed(named.as_id()));
        if (named_tid.has_value()) {
            bindings.push_back({.assoc = assoc_did, .tid = named_tid.as_id(), .named = true});
        }
    }

    for (auto didx = contract.funcs.begin(); didx != contract.funcs.end(); ++didx) {

        DefId ct_func_did = visit_and_resolve_if_needed(context.def_id(didx));
        const Def ct_func_def = context.def(ct_func_did);

        OptId<DefId> maybe_matching_named_func_in_struct
            = context.look_up_local_variable(scope, ct_func_def.name);

        OptId<DefId> maybe_different_orig{};
        if (maybe_matching_named_func_in_struct.has_value()) {
            // allow compt function pointer variables to be used like normal functions and work to
            // satisfy contracts

            maybe_different_orig = maybe_matching_named_func_in_struct; // save orig

            maybe_matching_named_func_in_struct = context.try_func_did(visit_and_resolve_if_needed(
                maybe_matching_named_func_in_struct.as_id())); // make sure fn is resolved

            if (maybe_different_orig.as_id() == maybe_matching_named_func_in_struct.as_id()) {
                maybe_different_orig = {}; // orig is same, so set to none
            }
        }

        if (maybe_matching_named_func_in_struct.empty()) {
            if (!diag) {
                return true;
            }
            auto d0 = context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(owner_did), diag_code::only_message_value_is_meaningful,
                diag_type::error,
                DiagnosticStructDoesNotDefineBlankForContract{.struct_name = owner_name,
                                                              .func_name = ct_func_def.name,
                                                              .contract_did = contract_did,
                                                              .is_struct = owner_is_struct});
            dlinker.link(d0);
            dlinker.link(context.emplace_diagnostic_with_message_value(
                ct_func_def.span, diag_code::declared_in_contract_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = ct_func_def.name}));
            cooked = true;
            continue;
        }

        // ensure resolved
        auto matched_fn_did
            = visit_and_resolve_if_needed(maybe_matching_named_func_in_struct.as_id());

        // all of a type's contract impls share a method scope, so the fn can come from another one
        const DefId found_did
            = maybe_different_orig.get_or(maybe_matching_named_func_in_struct.as_id());
        const auto note_if_from_other_impl = [&] {
            const OptId<DefId> origin = context.def(found_did).parent;
            if (origin.empty() || origin.as_id() == owner_did) {
                return;
            }
            const ast_stmt_t* origin_node = context.def_ast_node(origin.as_id());
            if (origin_node && origin_node->type == AST_STMT_CONTRACT_IMPL) {
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    context.name_span_for_def(origin.as_id()),
                    diag_code::defined_in_this_contract_impl, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = ct_func_def.name}));
            }
        };

        if (const auto maybe_instance
            = gaining ? OptId<DefId>{}
                      : try_instance_for_contract_fn(matched_fn_did, ct_func_did,
                                                     contract_request_span)) {
            matched_fn_did = maybe_instance.as_id();
        }

        const Def& matching_def = context.def(matched_fn_did);

        if (!matching_def.holds<DefFunction>()) {
            if (!diag) {
                return true;
            }
            const auto code = matching_def.holds<DefGenericFunction>()
                                  ? diag_code::raw_use_of_generic_function
                                  : diag_code::not_a_function;
            auto d = context.emplace_diagnostic(
                matching_def.span, diag_code::only_message_value_is_meaningful, diag_type::error,
                DiagnosticStructDoesNotDefineBlankForContract{.struct_name = owner_name,
                                                              .func_name = ct_func_def.name,
                                                              .contract_did = contract_did,
                                                              .is_struct = owner_is_struct},
                DiagnosticSubCode{.sub_code = code});
            dlinker.link(d);
            note_if_from_other_impl();
            cooked = true;
            continue;
        }
        // a method whose `requires` is false only means the type lacks the contract
        if (matching_def.as<DefFunction>().requires_unmet) {
            if (owner_is_struct) {
                context.contract_set_for_struct_did(owner_did).insert(contract_did,
                                                                      OptTombId<DefId>{Opt::tomb});
            }
            return true;
        }

        if (contract_def.compt && !matching_def.compt) {
            if (!diag) {
                return true;
            }
            dlinker.link(context.emplace_diagnostic_with_message_value(
                matching_def.span, diag_code::should_be_declared_compt, diag_type::error,
                DiagnosticSymbolBeforeMessage{.sid = matching_def.name}));
            note_if_from_other_impl();
            dlinker.link(context.emplace_diagnostic_with_message_value(
                ct_func_def.span, diag_code::declared_in_contract_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = ct_func_def.name}));
        }

        if (!context.func_sigs_match_for_contract(ct_func_did, matched_fn_did, self_tid)) {
            if (!diag) {
                return true;
            }
            if (signature_is_poisoned(ct_func_def) || signature_is_poisoned(matching_def)) {
                cooked = true; // already reported
                continue;
            }
            dlinker.link(context.emplace_diagnostic(
                context.name_span_for_def(matched_fn_did),
                diag_code::only_message_value_is_meaningful, diag_type::error,
                DiagnosticStructDoesNotDefineBlankForContract{.struct_name = owner_name,
                                                              .func_name = ct_func_def.name,
                                                              .contract_did = contract_did,
                                                              .is_struct = owner_is_struct},
                DiagnosticSubCode{.sub_code
                                  = diag_code::function_signature_does_not_match_contract}));
            if (maybe_different_orig.has_value()) {
                const Def& orig_def = context.def(maybe_different_orig.as_id());
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    orig_def.span, diag_code::declared_here_as_compt_fn_pointer, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = orig_def.name}));
            }

            dlinker.link(context.report_function_disagreement_with_contract(
                ct_func_did, matched_fn_did, self_tid));
            note_if_from_other_impl();

            dlinker.link(context.emplace_diagnostic_with_message_value(
                ct_func_def.span, diag_code::declared_in_contract_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = ct_func_def.name}));

            cooked = true;
            continue;
        }

        for_each_signature_pair(
            context, ct_func_did, matched_fn_did, [&](TypeId ct_tid, TypeId fn_tid) {
                const auto [assoc, deduced] = find_associated_type(context, ct_tid, fn_tid);
                if (assoc.empty()) {
                    return;
                }
                const auto bound = std::ranges::find(bindings, assoc.as_id(), &AssocBinding::assoc);
                if (bound == bindings.end()) {
                    bindings.push_back({.assoc = assoc.as_id(),
                                        .tid = context.with_mut(deduced, false),
                                        .named = false});
                    return;
                }
                if (context.equivalent_type_ignoring_mut(bound->tid, deduced)) {
                    return;
                }
                cooked = true;
                if (!diag) {
                    return;
                }
                const SymbolId name = context.def(assoc.as_id()).name;
                const Span deduced_span = context.type(deduced).span;
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    deduced_span, diag_code::only_message_value_is_meaningful, diag_type::error,
                    DiagnosticAssocTypeConflict{
                        .name = name, .first_tid = bound->tid, .got_tid = deduced}));
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    context.type(bound->tid).span,
                    bound->named ? diag_code::associated_type_named_here_as
                                 : diag_code::associated_type_first_deduced_here_as,
                    diag_type::note,
                    DiagnosticIdentifierBeforeMessageAndTypeAfter{
                        .sid_slice = context.freeze_id_vec({name}), .tid = bound->tid}));
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    deduced_span, diag_code::replace_with, diag_type::help,
                    DiagnosticCanonicalTypeAfterMessage{.tid = bound->tid}));
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    ct_func_def.span, diag_code::declared_in_contract_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = ct_func_def.name}));
            });
        if (cooked && !diag) {
            return true;
        }
    }

    for (auto didx = contract.associated_types.begin();
         !cooked && didx != contract.associated_types.end(); ++didx) {
        const Def& assoc_def = context.def(context.def_id(didx));
        if (std::ranges::contains(bindings, context.def_id(didx), &AssocBinding::assoc)) {
            continue;
        }
        if (!diag) {
            return true;
        }
        dlinker.link(context.emplace_diagnostic_with_message_value(
            contract_request_span, diag_code::does_not_name_associated_type, diag_type::error,
            DiagnosticSymbolBeforeAndAfterMessage{.before_sid = owner_name,
                                                  .after_sid = assoc_def.name}));
        dlinker.link(context.emplace_diagnostic_with_message_value(
            context.name_span_for_def(owner_did), diag_code::add, diag_type::help,
            DiagnosticSymbolAfterMessage{
                .sid
                = context.symbol_id(std::string{"deftype "}
                                    + context.symbol_id_to_cstr(assoc_def.name) + " = Type;")}));
        dlinker.link(context.emplace_diagnostic_with_message_value(
            assoc_def.span, diag_code::declared_in_contract_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = assoc_def.name}));
        cooked = true;
    }

    const ast_stmt_t* contract_node = context.def_ast_node(contract_did);
    if (!cooked && contract_node && contract_node->stmt.contract_decl.requires_clause.cond) {
        const ast_requires_clause_t& clause = contract_node->stmt.contract_decl.requires_clause;
        const ast_expr_t* requires_expr = clause.cond;
        const FileId fid = contract_def.span.file_id;
        const Span requires_span{context, fid, requires_expr};
        const ScopeId requires_scope = context.make_small_scope(contract.scope, requires_span);
        context.register_generated_deftype(requires_scope, context.symbol_id<"Self">(), self_tid,
                                           contract_did, requires_span);
        for (const AssocBinding& b : bindings) {
            context.register_generated_deftype(requires_scope, context.def(b.assoc).name, b.tid,
                                               contract_did, requires_span);
        }
        const auto maybe_eid = ComptExprSolver{context, *this}.solve_expr(
            fid, requires_scope, requires_expr, context.type_for_builtin(builtin_type::boolean));
        if (maybe_eid.empty() || !context.exec(maybe_eid.as_id()).holds<ExecConst>()) {
            cooked = true;
        } else if (!context.exec(maybe_eid.as_id()).as<ExecConst>().as<bool>()) {
            if (!diag) {
                return true;
            }
            const auto maybe_msg = solve_requires_msg(fid, requires_scope, clause);
            dlinker.link(
                maybe_msg.has_value()
                    ? context.emplace_custom_error(contract_request_span, maybe_msg.as_id())
                    : context.emplace_diagnostic_with_message_value(
                          contract_request_span, diag_code::does_not_satisfy_requires_clause_of,
                          diag_type::error,
                          DiagnosticTypeBeforeMessageAndContractAfter{
                              .tid = self_tid, .contract_did = contract_did}));
            dlinker.link(context.emplace_diagnostic(
                requires_span, diag_code::requires_clause_is_false, diag_type::note));
            for (const AssocBinding& b : bindings) {
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    context.type(b.tid).span,
                    b.named ? diag_code::associated_type_named_here_as
                            : diag_code::associated_type_deduced_as,
                    diag_type::note,
                    DiagnosticIdentifierBeforeMessageAndTypeAfter{
                        .sid_slice = context.freeze_id_vec({context.def(b.assoc).name}),
                        .tid = b.tid}));
            }
            cooked = true;
        }
    }

    if (!cooked) {
        // the type can now name what the contract's deftypes alias, unless it has its own
        const IdSlice<DefId> members = context.ordered_defs_for(contract_did);
        for (auto didx = members.begin(); didx != members.end(); ++didx) {
            const DefId did = context.def_id(didx);
            const ast_stmt_t* node = context.def_ast_node(did);
            if (node->type == AST_STMT_DEFTYPE && node->stmt.deftype.aliased_type_expr
                && context.look_up_local_type(scope, context.def(did).name).empty()) {
                context.insert_type(scope, context.def(did).name, did);
            }
        }
    } else if (diag && dlinker.first_in_chain().has_value()) {
        dlinker.link(context.emplace_diagnostic_with_message_value(
            contract_def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = contract_def.name}));
    }
    return cooked;
}

bool DefVisitor::type_has_or_gains_contract(TypeId tid, DefId contract_did, bool diag) {
    if (context.def(contract_did).holds<DefGenericContract>()) { // bare, so any instance will do
        return context.try_contract_gen_args(*this, tid, contract_did, true).has_value();
    }
    if (context.type_has_contract(*this, tid, contract_did)) {
        return true;
    }
    const TypeId self_tid = context.with_mut(context.try_decay(tid), false);
    if (TypeTransformer<TypeContainsVar>{context}(self_tid)) {
        return false;
    }
    // only had thru what it holds, since having the method alone isn't enough
    if (contract_did == context.destruct_contract_did()) {
        return !context.type_is_copyable(self_tid);
    }
    const auto maybe_nominal_did = context.try_nominal_def_for_type(self_tid);
    if (maybe_nominal_did.has_value()) {
        visit_and_resolve_if_needed(maybe_nominal_did.as_id());
        if (context.type_has_contract(*this, tid, contract_did)) {
            return true;
        }
    }
    auto [contract_set, method_scope]
        = context.contract_set_and_method_scope_for_type(self_tid, context.type(self_tid).span);
    if (contract_set.at(contract_did).is_tomb()) {
        // only to explain why, since the outcome can't change
        if (diag && maybe_nominal_did.has_value()) {
            try_satisfy_contract(maybe_nominal_did.as_id(), method_scope, self_tid, contract_did,
                                 true, true);
        }
        return false;
    }
    // gained entries are their own source, so explicit ones can replace them; inserted up front so
    // cycles (e.g. through a `requires`) assume it's satisfied
    contract_set.insert(contract_did, contract_did);
    if (!try_satisfy_contract(maybe_nominal_did.get_or(contract_did), method_scope, self_tid,
                              contract_did, diag && maybe_nominal_did.has_value(), true)) {
        return true;
    }
    contract_set.insert(contract_did, OptTombId<DefId>{Opt::tomb});
    return false;
}

bool DefVisitor::all_members_have_contract(TypeId tid, DefId contract_did) {
    const TypeId decayed = context.try_decay(tid);
    const auto members_have_it = [&](IdSlice<DefId> members) {
        for (const auto didx : members) {
            const Def& member = context.def(visit_and_resolve_if_needed(context.def_id(didx)));
            if (member.holds<DefVariable>()
                && !type_has_or_gains_contract(member.as<DefVariable>().type_id, contract_did,
                                               false)) {
                return false;
            }
        }
        return true;
    };
    if (context.type(decayed).holds<TypeArr>()) {
        return type_has_or_gains_contract(context.type(decayed).as<TypeArr>().inner, contract_did,
                                          false);
    }
    const auto maybe_did = context.try_def_for_type(decayed);
    if (maybe_did.empty()) {
        return type_has_or_gains_contract(decayed, contract_did, false);
    }
    const Def& d = context.def(visit_and_resolve_if_needed(maybe_did.as_id()));
    if (d.holds<DefStruct>()) {
        return members_have_it(d.as<DefStruct>().ordered_members);
    }
    if (d.holds<DefUnion>()) {
        return members_have_it(d.as<DefUnion>().ordered_members);
    }
    if (d.holds<DefVariant>()) {
        for (const auto didx : d.as<DefVariant>().ordered_members) {
            const Def& field = context.def(context.def_id(didx));
            if (field.holds<DefVariantField>()
                && !members_have_it(field.as<DefVariantField>().members)) {
                return false;
            }
        }
        return true;
    }
    return type_has_or_gains_contract(decayed, contract_did, false);
}

bool DefVisitor::requires_unmet(FileId fid, ScopeId scope, const ast_expr_t* requires_expr) {
    if (!requires_expr) {
        return false;
    }
    const auto maybe_eid = ComptExprSolver{context, *this}.solve_expr(
        fid, scope, requires_expr, context.type_for_builtin(builtin_type::boolean));
    return maybe_eid.empty() || !context.exec(maybe_eid.as_id()).holds<ExecConst>()
           || !context.exec(maybe_eid.as_id()).as<ExecConst>().as<bool>();
}

OptId<SymbolId> DefVisitor::solve_requires_msg(FileId fid, ScopeId scope,
                                               const ast_requires_clause_t& clause) {
    if (!clause.msg) {
        return {};
    }
    const auto maybe_eid = ComptExprSolver{context, *this}.solve_builtin_compt_expr(
        fid, scope, clause.msg, builtin_type::str);
    if (maybe_eid.empty()) {
        return {};
    }
    const auto str = context.exec(maybe_eid.as_id()).try_as<ExecConst>();
    return str && str->holds<SymbolId>() ? str->as<SymbolId>() : OptId<SymbolId>{};
}

void DefVisitor::check_requires(DefId did, ScopeId scope, const ast_requires_clause_t& clause) {
    const FileId fid = context.def(did).span.file_id;
    const auto prior_error_cnt = context.error_count();
    if (!requires_unmet(fid, scope, clause.cond)) {
        return;
    }
    context.mark_requires_unmet(did);
    if (context.error_count() == prior_error_cnt) {
        const Span span{context, fid, clause.cond};
        const auto maybe_msg = solve_requires_msg(fid, scope, clause);
        if (maybe_msg.has_value()) {
            context.emplace_custom_error(
                span, maybe_msg.as_id(),
                DiagnosticSubCode{.sub_code = diag_code::requires_clause_is_false});
            return;
        }
        context.emplace_diagnostic_with_message_value(
            span, diag_code::is_unavailable_since_its_requires_clause_is_false, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = context.def(did).name});
    }
}

bool DefVisitor::try_satisfy_contracts(DefId struct_did, ScopeId scope, TypeId self_tid,
                                       IdSlice<DefId> contract_dids) {
    bool cooked = false;
    for (auto didx = contract_dids.begin(); didx != contract_dids.end(); ++didx) {
        cooked |= try_satisfy_contract(struct_did, scope, self_tid, context.def_id(didx));
    }
    return cooked;
}

[[nodiscard]] std::optional<IdSlice<GenericParamId>>
DefVisitor::resolve_generic_params(FileId fid, ScopeId scope,
                                   ast_slice_of_generic_params_t gen_params) {
    llvm::SmallVector<GenericParamId> param_vec;
    BackedInlineIdMap<SymbolId, GenericParamId> param_map{};
    bool cooked = false;
    for (size_t i = 0; i < gen_params.len; ++i) {
        const OptId<GenericParamId> maybe_param_id
            = resolve_generic_param(fid, scope, gen_params.start[i]);
        if (maybe_param_id.empty()) {
            cooked = true;
            continue;
        }
        const Id<GenericParam> param_id = maybe_param_id.as_id();
        const SymbolId name = context.gen_param(param_id).name;
        const OptId<GenericParamId> maybe_defined_already = param_map.at(name);
        if (param_map.contains(name)) {
            const auto d0 = context.emplace_diagnostic_with_message_value(
                context.gen_param(param_id).span, diag_code::redefined_symbol_colon,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = name});
            const auto d1
                = context.emplace_diagnostic(context.gen_param(maybe_defined_already.as_id()).span,
                                             diag_code::previous_def_here, diag_type::note);
            context.link_diagnostic(d0, d1);
            cooked = true;
            continue;
        }

        param_map.insert(name, param_id); // register name -> param_id mapping to check redefinition
        param_vec.push_back(
            param_id); // add param_id to list of all params to be made into a param slice
    }

    if (cooked) {
        return {};
    }
    return context.freeze_id_vec(param_vec);
}
[[nodiscard]] OptId<GenericParamId>
DefVisitor::resolve_generic_param(FileId fid, ScopeId scope,
                                  const ast_generic_parameter_t* gen_param) {

    switch (gen_param->tag) {
    case AST_GENERIC_PARAM_TYPE: {
        if (!gen_param->param.generic_type->valid) {
            return {};
        }
        const auto* id = gen_param->param.generic_type->id;
        const SymbolId name = context.symbol_id(id);
        IdSlice<DefId> contracts = resolve_contracts_for_generic_param(
            fid, scope, gen_param->param.generic_type->contract_ids);
        const GenericParamId pid
            = context.emplace_generic_param(Span{context, fid, gen_param->first, gen_param->last},
                                            GenericParamType{contracts}, name);
        if (gen_param->default_arg.type) {
            const auto maybe_default_tid = TypeResolver{context, *this}.resolve_type(
                fid, scope, gen_param->default_arg.type);
            if (maybe_default_tid.empty()) {
                return {};
            }
            context.set_gen_param_default(pid,
                                          context.emplace_generic_arg(maybe_default_tid.as_id()));
        }
        return pid;
    }
    case AST_GENERIC_PARAM_VAR: {
        const auto gen_var = *gen_param->param.generic_var;

        if (!gen_var.valid) {
            return {};
        }

        const auto maybe_tid = TypeResolver{context, *this}.resolve_type(fid, scope, gen_var.type);
        if (maybe_tid.empty()) {
            return {};
        }
        SymbolId name = context.symbol_id(gen_var.name);
        DiagLinker dl{context};

        if (TypeTransformer<TypeContainsMut>{context}(maybe_tid.as_id())) {
            dl.link(context.emplace_diagnostic_with_message_value(
                context.type(maybe_tid.as_id()).span, diag_code::invalid_type_for_generic_paramter,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = name}));
            dl.link(context.emplace_diagnostic(
                context.type(maybe_tid.as_id()).span,
                diag_code::generic_parameter_variable_must_be_immutable, diag_type::note));
            return {};
        }
        const GenericParamId pid
            = context.emplace_generic_param(Span{context, fid, gen_param->first, gen_param->last},
                                            GenericParamVariable{.type = maybe_tid.as_id()}, name);
        if (gen_param->default_arg.value) {
            const auto maybe_default_eid = ComptExprSolver{context, *this}.solve_expr(
                fid, scope, gen_param->default_arg.value, maybe_tid.as_id());
            if (maybe_default_eid.empty()) {
                return {};
            }
            context.set_gen_param_default(pid,
                                          context.emplace_generic_arg(maybe_default_eid.as_id()));
        }
        return pid;
    }
    case AST_GENERIC_PARAM_INVALID:
        return {};
    }

    return {};
}

IdSlice<DefId> DefVisitor::resolve_contracts_for_generic_param(FileId fid, ScopeId scope,
                                                               ast_slice_of_exprs_t contracts) {

    llvm::SmallVector<DefId> contract_vec{};

    auto valid = +[](const ast_expr_t* expr) -> bool {
        return expr->type == AST_EXPR_ID || expr->type == AST_EXPR_GENERIC_ID;
    };

    for (size_t i = 0; i < contracts.len; ++i) {
        const ast_expr_t* contract = contracts.start[i];
        if (is_opt_out(contract)) {
            context.emplace_diagnostic(Span{context, fid, contract},
                                       diag_code::cannot_opt_out_of_contracts_here,
                                       diag_type::error);
            return {};
        }
        if (!valid(contract)) {
            return {};
        }
        Span span{context, fid, contract};
        IdSlice<SymbolId> sid_slice{};
        OptId<DefId> maybe_did{};
        if (contract->type == AST_EXPR_ID) {
            const auto id_slice = contract->expr.id.slice;
            sid_slice = context.symbol_slice(id_slice);
            maybe_did = context.look_up_scoped_type(scope, sid_slice, span);
        } else {
            const auto id_slice = contract->expr.generic_id.slice;
            sid_slice = context.symbol_slice(id_slice);
            const auto maybe_generic_args = ComptExprSolver{context, *this}.lower_generic_args(
                fid, scope, contract->expr.generic_id.args, false);
            if (maybe_generic_args.empty()) {
                return {};
            }
            const auto prior_diag_cnt = context.diagnostic_count();
            maybe_did = context.look_up_scoped_type_generic(*this, scope, sid_slice, span,
                                                            maybe_generic_args.as_id());
            if (maybe_did.empty() && context.diagnostic_count() != prior_diag_cnt) {
                return {}; // found, but bad args
            }
        }
        if (maybe_did.empty()) {
            const Span id_span{context, fid,
                               contract->type == AST_EXPR_ID ? contract->expr.id.slice
                                                             : contract->expr.generic_id.slice};
            context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, id_span,
                                             {.sub_code = diag_code::not_a_contract});
            return {};
        }
        // bare means all defaults
        if (const auto maybe_inst = context.try_all_defaults_instance(
                *this, visit_and_resolve_if_needed(maybe_did.as_id()), span)) {
            if (maybe_inst->empty()) {
                return {};
            }
            maybe_did = maybe_inst.value();
        }
        if (!context.def(visit_and_resolve_if_needed(maybe_did.as_id()))
                 .holds_any_of<DefContract, DefGenericContract>()) {
            context.report_invalid_contract(maybe_did.as_id(), sid_slice, span);
            return {};
        }
        contract_vec.push_back(maybe_did.as_id());
    }
    return context.freeze_id_vec(contract_vec);
}

/// contract impl / `has` clause that mentions `contract_did`
DiagnosticId DefVisitor::note_first_satisfied_here(DefId source, DefId contract_did) {
    if (const Def& def = context.def(source); def.holds<DefStruct>()) {
        const DefStruct& strct = def.as<DefStruct>();
        for (HirSize i = 0; i < strct.contracts.len(); i++) {
            if (context.def_id(strct.contracts.first().at(i)) == contract_did) {
                return note_first_satisfied_here(
                    context.contract_clause_span(strct.contract_spans_begin + i), contract_did);
            }
        }
    }
    return note_first_satisfied_here(context.name_span_for_def(source), contract_did);
}

DiagnosticId DefVisitor::note_first_satisfied_here(Span span, DefId contract_did) {
    return context.emplace_diagnostic_with_message_value(
        span, diag_code::first_satisfied_here, diag_type::note,
        DiagnosticSymbolBeforeMessage{.sid = context.def(contract_did).name});
}

static Span contract_ref_span(Context& context, FileId fid, const ast_expr_t* contract) {
    return contract->type == AST_EXPR_ID ? Span{context, fid, contract->expr.id.slice}
                                         : Span{context, fid, contract->expr.generic_id.slice};
}

[[nodiscard]] OptId<DefId> DefVisitor::resolve_contract_ref(FileId fid, ScopeId scope,
                                                            const ast_expr_t* contract,
                                                            DiagLinker& dlinker) {
    const auto t = contract->type;
    if (is_opt_out(contract)) {
        dlinker.link(context.emplace_diagnostic(Span{context, fid, contract},
                                                diag_code::cannot_opt_out_of_contracts_here,
                                                diag_type::error));
        return {};
    }
    if (t != AST_EXPR_ID && t != AST_EXPR_GENERIC_ID) {
        return {};
    }
    const Span ctr_span = contract_ref_span(context, fid, contract);

    OptId<DefId> maybe_contract_did{};
    IdSlice<SymbolId> sid_slice{};
    if (t == AST_EXPR_ID) {
        sid_slice = context.symbol_slice(contract->expr.id.slice);
        maybe_contract_did = context.look_up_scoped_type(scope, sid_slice, ctr_span);
    } else {
        const auto maybe_gen_args = ComptExprSolver{context, *this}.lower_generic_args(
            fid, scope, contract->expr.generic_id.args, false);
        if (maybe_gen_args.empty()) {
            return {};
        }
        sid_slice = context.symbol_slice(contract->expr.generic_id.slice);
        const auto prior_diag_cnt = context.diagnostic_count();
        maybe_contract_did = context.look_up_scoped_type_generic(*this, scope, sid_slice, ctr_span,
                                                                 maybe_gen_args.as_id());
        if (maybe_contract_did.empty() && context.diagnostic_count() != prior_diag_cnt) {
            return {}; // found, but bad args
        }
    }
    if (maybe_contract_did.empty()) {
        dlinker.link(context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, ctr_span,
                                                      {.sub_code = diag_code::not_a_contract}));
        return {};
    }
    DefId contract_did = visit_as_dependent(maybe_contract_did.as_id());
    // bare means all defaults
    if (const auto maybe_inst = context.try_all_defaults_instance(*this, contract_did, ctr_span)) {
        if (maybe_inst->empty()) {
            return {};
        }
        contract_did = maybe_inst->as_id();
    }
    if (!context.def(contract_did).holds<DefContract>()) {
        dlinker.link(context.report_invalid_contract(contract_did, sid_slice, ctr_span));
        return {};
    }
    return contract_did;
}

[[nodiscard]] DefVisitor::StructContracts
DefVisitor::supply_and_get_contracts_for_struct(ScopeId containing_scope, DefId did,
                                                ast_slice_of_exprs_t contracts) {
    if (contracts.len == 0) {
        return {.dids = {}, .spans_begin = 0};
    }
    const FileId fid = context.def(did).span.file_id;
    llvm::SmallVector<DefId> contract_dids{};
    // parallel to `contract_dids`
    llvm::SmallVector<Span> clause_spans{};
    DiagLinker dlinker{context};
    for (HirSize i = 0; i < contracts.len; i++) {
        const ast_expr_t* contract = without_opt_out(contracts.start[i]);
        const auto maybe_contract_did
            = resolve_contract_ref(fid, containing_scope, contract, dlinker);
        if (maybe_contract_did.empty()) {
            continue;
        }
        const DefId contract_did = maybe_contract_did.as_id();
        // try to insert contract into struct's scope
        auto& contract_set = context.contract_set_for_struct_did(did);
        const Span clause_span = contract_ref_span(context, fid, contract);
        if (const auto first_source = contract_set.at(contract_did);
            first_source && first_source.as_id() != contract_did) {
            // do diagnostics for the redefinition
            dlinker.link(context.emplace_diagnostic_with_message_value(
                clause_span, diag_code::already_has_contract, diag_type::error,
                DiagnosticSymbolBeforeAndAfterMessage{.before_sid = context.def(did).name,
                                                      .after_sid
                                                      = context.def(contract_did).name}));
            // a repeat in this clause, since `DefStruct` isn't set yet
            const auto* earlier = llvm::find(contract_dids, contract_did);
            dlinker.link(earlier != contract_dids.end()
                             ? note_first_satisfied_here(
                                   clause_spans[earlier - contract_dids.begin()], contract_did)
                             : note_first_satisfied_here(first_source.as_id(), contract_did));
            continue;
        }
        if (is_opt_out(contracts.start[i])) {
            contract_set.insert(contract_did, OptTombId<DefId>{Opt::tomb});
            continue;
        }
        contract_set.insert(contract_did, did);
        contract_dids.push_back(contract_did);
        clause_spans.push_back(clause_span);
    }

    const HirSize spans_begin = context.record_contract_clause_spans(clause_spans);
    return {.dids = context.freeze_id_vec(contract_dids), .spans_begin = spans_begin};
}

void DefVisitor::resolve_contract_impl(DefId did, const ast_stmt_contract_impl_t& impl) {
    const FileId fid = context.def(did).span.file_id;
    const ScopeId scope = context.containing_scope(did);
    DiagLinker dlinker{context};
    const ast_expr_t* contract = without_opt_out(impl.contract);
    const auto maybe_contract_did = resolve_contract_ref(fid, scope, contract, dlinker);
    const auto maybe_for_tid = TypeResolver{context, *this}.resolve_type(fid, scope, impl.for_type);
    const auto poison_fns = [this, did] {
        for (const auto didx : context.static_defs_for(did)) {
            context.set_resol_state_of(context.def_id(didx), Def::resol_state::resolved);
        }
    };
    if (maybe_contract_did.empty() || maybe_for_tid.empty()) {
        poison_fns();
        return;
    }
    const DefId contract_did = maybe_contract_did.as_id();
    const TypeId for_tid = maybe_for_tid.as_id();
    const Span for_span{context, fid, impl.for_type->first, impl.for_type->last};
    const Type& for_type = context.type(for_tid);
    if (for_type.holds<TypeRef>()) {
        context.emplace_diagnostic(for_span,
                                   diag_code::contracts_cannot_be_implemented_for_reference_types,
                                   diag_type::error);
        poison_fns();
        return;
    }
    const bool for_struct = for_type.holds<TypeStruct>() && !for_type.as<TypeStruct>().anonymous;
    if (contract_did == context.destruct_contract_did() && !for_struct
        && !for_type.holds<TypeVariant>()) {
        context.emplace_diagnostic(
            for_span, diag_code::destruct_can_only_be_implemented_for_structs_and_variants,
            diag_type::error);
        poison_fns();
        return;
    }
    if (const auto maybe_nominal_did = context.try_nominal_def_for_type(for_tid)) {
        visit_as_dependent(maybe_nominal_did.as_id());
    }
    const ScopeId impl_scope = context.scope_for_def(did);
    context.register_generated_deftype(impl_scope, context.symbol_id<"Self">(), for_tid, did,
                                       for_span);
    context.def(did).name
        = context.symbol_id("(" + std::string{context.symbol(context.def(contract_did).name)}
                            + " for " + type_to_string_without_muts(context, for_tid) + ")");

    auto [contract_set, method_scope]
        = context.contract_set_and_method_scope_for_type(for_tid, for_span);
    if (const auto first_source = contract_set.at(contract_did);
        first_source && first_source.as_id() != contract_did) {
        dlinker.link(context.emplace_diagnostic_with_message_value(
            contract_ref_span(context, fid, contract), diag_code::already_has_contract,
            diag_type::error,
            DiagnosticSymbolBeforeAndAfterMessage{
                .before_sid = context.symbol_id(type_to_string_without_muts(context, for_tid)),
                .after_sid = context.def(contract_did).name}));
        dlinker.link(note_first_satisfied_here(first_source.as_id(), contract_did));
        return;
    }
    if (is_opt_out(impl.contract)) {
        contract_set.insert(contract_did, OptTombId<DefId>{Opt::tomb});
        poison_fns();
        return;
    }
    contract_set.insert(contract_did, did);
    context.def(did).set_value(
        DefContractImpl{.scope = impl_scope, .contract = contract_did, .for_type = for_tid});
    for (const auto didx : context.static_defs_for(did)) {
        const DefId fn_did = context.def_id(didx);
        const SymbolId fn_name = context.def(fn_did).name;
        if (const auto maybe_prev = context.scope(method_scope).already_defines_variable(fn_name);
            maybe_prev && !context.is_implicit_default(maybe_prev.as_id())) {
            dlinker.link(context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(fn_did), diag_code::redefined_symbol_colon,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = fn_name}));
            dlinker.link(context.emplace_diagnostic(context.name_span_for_def(maybe_prev.as_id()),
                                                    diag_code::previous_def_here, diag_type::note));
            continue;
        }
        context.scope(method_scope).insert_variable(fn_name, fn_did);
    }
}

void DefVisitor::satisfy_contract_impl(DefId did) {
    const auto maybe_impl = context.def(did).try_as<DefContractImpl>();
    if (!maybe_impl) {
        return;
    }
    const DefContractImpl impl = maybe_impl.value();
    const auto maybe_method_scope = context.try_scope_for_type(impl.for_type);
    if (maybe_method_scope.empty()) {
        return;
    }
    try_satisfy_contract(did, maybe_method_scope.as_id(), impl.for_type, impl.contract);
}

void DefVisitor::begin_contract_impl_resolution() {
    std::vector<std::pair<DefId, DefId>> origin_and_impl;
    std::vector<DefId> unkeyed;
    for (const DefId impl_did : context.contract_impls()) {
        const ast_expr_t* contract
            = without_opt_out(context.def_ast_node(impl_did)->stmt.contract_impl.contract);
        OptId<DefId> maybe_origin{};
        if (contract->type == AST_EXPR_ID || contract->type == AST_EXPR_GENERIC_ID) {
            const auto id_slice = contract->type == AST_EXPR_ID ? contract->expr.id.slice
                                                                : contract->expr.generic_id.slice;
            maybe_origin = context.look_up_scoped_type_bypassing_visibility(
                context.containing_scope(impl_did), context.symbol_slice(id_slice));
        }
        if (maybe_origin.has_value()) {
            origin_and_impl.emplace_back(maybe_origin.as_id(), impl_did);
        } else {
            unkeyed.push_back(impl_did);
        }
    }
    context.begin_contract_impl_resolution(std::move(origin_and_impl), std::move(unkeyed));
}

void DefVisitor::resolve_pending_uses() {
    std::vector<DefId> pending = context.uses();
    bool progress = true;
    while (progress && !pending.empty()) {
        progress = false;
        std::vector<DefId> still_pending;
        for (const DefId did : pending) {
            if (use_is_ready(did, pending)) {
                visit_as_independent(did);
                progress = true;
            } else {
                still_pending.push_back(did);
            }
        }
        pending = std::move(still_pending);
    }
    // what's left either doesn't exist, is a cycle of wildcards, or names something only generated
    // during resolution (e.g. a struct's `Self`), so leave it to the in-order top-level visit
}

bool DefVisitor::use_is_ready(DefId use_did, const std::vector<DefId>& pending) {
    const ast_stmt_use_t use = context.def_ast_node(use_did)->stmt.use;
    const ScopeId scope = context.containing_scope(use_did);
    const IdSlice<SymbolId> sid_slice = context.symbol_slice(use.id);

    // mirrors the look up order of `resolve_use_stmt`, but w/o diagnostics
    OptId<DefId> found = context.look_up_scoped_namespace_bypassing_visibility(scope, sid_slice);
    if (!use.mod && found.empty()) {
        found = context.look_up_scoped_type_bypassing_visibility(scope, sid_slice);
    }
    if (!use.mod && found.empty()) {
        found = context.look_up_scoped_variable_bypassing_visibility(scope, sid_slice);
    }
    if (!use.mod && found.empty() && sid_slice.len() >= 2) {
        // variation of a generic variant
        const auto maybe_variant = context.look_up_scoped_type_bypassing_visibility(
            scope, sid_slice.sub_slice_n(sid_slice.len() - 1));
        const ast_stmt_t* const node
            = maybe_variant.has_value() ? context.def_ast_node(maybe_variant.as_id()) : nullptr;
        if (node && node->type == AST_STMT_VARIANT_DEF
            && context.def(maybe_variant.as_id()).generic) {
            found = maybe_variant;
        }
    }
    if (found.empty()) {
        return false;
    }
    if (!use.wildcard) {
        return true;
    }
    // a wildcard copies its source scope, so wait on any pending uses into that scope
    const auto maybe_src_scope = context.try_scope_for_def(found.as_id());
    if (maybe_src_scope.empty()) {
        return true; // reported on resolution
    }
    return std::ranges::none_of(pending, [&](DefId other) {
        return other != use_did && context.resol_state_of(other) != Def::resol_state::resolved
               && context.containing_scope(other) == maybe_src_scope.as_id();
    });
}

void DefVisitor::resolve_use_stmt(FileId fid, ScopeId scope, const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_USE);
    const Span span{context, fid, stmt};
    const ast_stmt_use_t use = stmt->stmt.use;
    const IdSlice<SymbolId> sid_slice = context.symbol_slice(use.id);
    // to be used as the name
    const token_t* last_symbol = use.id.start[use.id.len - 1];
    const Span id_span{span.file_id, context.ast(span.file_id).buffer(), use.id.start[0],
                       last_symbol};
    const bool wildcard = use.wildcard;

    // by default, look up a mod (a namespace). If `use mod` was NOT explicitly specified, then
    // look for a type only if a mod was NOT found. This statys in line with the "favor modules"
    // philosophy
    const bool only_look_for_mod = use.mod;
    bool used_mod = true;
    bool used_var = false;
    OptId<DefId> used_did = context.look_up_scoped_namespace(scope, sid_slice, id_span);
    if (!only_look_for_mod && used_did.empty()) {
        used_did = context.look_up_scoped_type(scope, sid_slice, id_span);
        used_mod = false;
    }
    if (!only_look_for_mod && used_did.empty()) {
        used_did = context.look_up_scoped_variable(scope, sid_slice, id_span);
        used_var = true;
        if (used_did.has_value()
            && !context.def(visit_and_resolve_if_needed(used_did.as_id()))
                    .holds_any_of<DefFunction, DefGenericFunction, DefFunctionPrototype>()) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic_with_message_value(
                span, diag_code::cannot_use_variable, diag_type::error,
                DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice}));
            dl.link(context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(used_did.as_id()), diag_code::declared_here,
                diag_type::note, DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice}));
            return;
        }
    }

    if (!only_look_for_mod && used_did.empty() && sid_slice.len() >= 2) {
        const auto maybe_variant_did = context.look_up_scoped_type(
            scope, sid_slice.sub_slice_n(sid_slice.len() - 1), id_span);
        if (maybe_variant_did.has_value()
            && context.def(visit_as_dependent(maybe_variant_did.as_id()))
                   .holds<DefGenericVariant>()) {
            const DefId variant_did = maybe_variant_did.as_id();
            const SymbolId field_sid = context.symbol_id(last_symbol);
            const ast_stmt_t* field
                = context.find_generic_variant_field_decl(variant_did, field_sid);
            if (!field) {
                DiagLinker dl{context};
                dl.link(context.report_use_of_undeclared(scope, scope_kind::variable, sid_slice,
                                                         id_span));
                dl.link(context.emplace_diagnostic(
                    id_span, diag_code::is_not_a_variation_of_variant, diag_type::note,
                    DiagnosticSymbolBeforeAndAfterMessage{
                        .before_sid = field_sid, .after_sid = context.def(variant_did).name},
                    DiagnosticInfoNoPreview{}));
                return;
            }
            const DefId alias_did = context.register_def(
                field_sid,
                Span{context, context.def(variant_did).span.file_id,
                     field->stmt.variant_field_decl.name},
                {}, DefGenericVariantField{.generic_variant = variant_did}, field);
            context.scope(scope).insert_type(field_sid, alias_did);
            return;
        }
    }

    if (used_did.empty()) {
        const auto kind = only_look_for_mod ? scope_kind::namespacee : scope_kind::variable;
        context.report_use_of_undeclared(scope, kind, sid_slice, id_span,
                                         {.search_all_kinds = !only_look_for_mod});

        return; // don't insert!
    }

    if (context.def_has_unspecialed_generic_parent(used_did.as_id())) {
        auto d0 = context.emplace_diagnostic(
            id_span, diag_code::cannot_use_definition_with_a_generic_parent, diag_type::error);
        auto d1 = context.emplace_diagnostic(
            id_span,
            diag_code::use_a_deftype_to_create_a_simpler_type_alias_for_a_specialized_generic_type,
            diag_type::help);
        auto d2 = context.emplace_diagnostic(id_span, diag_code::deftypes_take_the_form_of,
                                             diag_type::note, DiagnosticInfoNoPreview{});
        context.link_diagnostic(d0, d1);
        context.link_diagnostic(d1, d2);
        return;
    }
    if (wildcard) {
        const auto maybe_scope
            = used_var ? std::nullopt : context.try_scope_for_def(used_did.as_id());
        if (maybe_scope.empty()) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                id_span, diag_code::cannot_use_wildcard_for, diag_type::error,
                DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice},
                DiagnosticSubCode{.sub_code = diag_code::has_no_corresponding_scope}));
            dl.link(context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(used_did.as_id()), diag_code::declared_here,
                diag_type::note, DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice}));
            return;
        }
        context.scope(maybe_scope.as_id())
            .for_each_local_namespace([this, scope](ScopeIdMap::Entry e) {
                context.scope(scope).insert_namespace(e.key(), e.val());
            });
        context.scope(maybe_scope.as_id()).for_each_local_type([this, scope](ScopeIdMap::Entry e) {
            context.scope(scope).insert_type(e.key(), e.val());
        });
        context.scope(maybe_scope.as_id())
            .for_each_local_variable([this, scope](ScopeIdMap::Entry e) {
                if (context.def(visit_and_resolve_if_needed(e.val()))
                        .holds_any_of<DefFunction, DefGenericFunction, DefFunctionPrototype>()) {
                    context.scope(scope).insert_variable(e.key(), e.val());
                }
            });
    } else {
        // insert base name into containing scope
        if (used_mod) {
            context.scope(scope).insert_namespace(context.symbol_id(last_symbol), used_did.as_id());
        } else if (used_var) {
            context.scope(scope).insert_variable(context.symbol_id(last_symbol), used_did.as_id());
        } else {
            context.scope(scope).insert_type(context.symbol_id(last_symbol), used_did.as_id());
        }
    }
}

} // namespace hir
