//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_HIR_EXPR_SOLVER_COMMON_HPP
#define BEARC_COMPILER_HIR_EXPR_SOLVER_COMMON_HPP

#include "compiler/ast/expr.h"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/deduction.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/expr_solver.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/inline_id_map.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/type_resolver.hpp"
#include "llvm/ADT/SmallBitVector.h"

#include <functional>
#include <utility>

namespace hir {

enum class compt_or_runtime : uint8_t {
    compt,
    runtime,
};

template <class Solver>
[[nodiscard]] static inline OptId<ExecId>
solve_expr_helper(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                  const ast_expr_t* expr, OptId<TypeId> maybe_into_tid = {}) {
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        return solver.solve_expr(fid, scope, expr, maybe_into_tid);
    } else {
        return solver.solve_expr(fid, LexicalCtx{.scope = scope, .map = maybe_move_map.as_id()},
                                 expr, maybe_into_tid);
    }
}

/// operands of one expression, solved in the order that they're evaluated
template <class Solver> class HeldOperands {
    Solver& solver;
    llvm::SmallVector<RuntimeSolver::HeldOperand, 4> held{};
    size_t live_depth;
    /// the caller's map while it's skipping operands, and what to put back
    OptId<MoveMapId>* map{};
    OptId<MoveMapId> outer_map{};

  public:
    explicit HeldOperands(Solver& solver) : solver{solver}, live_depth{solver.live_depth()} {}
    HeldOperands(const HeldOperands&) = delete;
    HeldOperands& operator=(const HeldOperands&) = delete;
    ~HeldOperands() { release(); }

    /// what to use in place of `eid`, solved from `expr`
    [[nodiscard]] ExecId hold(ExecId eid, const ast_expr_t* expr = nullptr) {
        if (const auto operand = solver.hold_operand(eid)) {
            held.push_back(operand.value());
            eid = operand->held;
        }
        solver.settle_skipped_operand(expr, live_depth);
        if (map) {
            *map = solver.note_early_operand(eid, map->as_id(), live_depth);
        }
        live_depth = solver.live_depth();
        return eid;
    }

    /// leaves `expr` to be solved after the operands past it, whose moves `maybe_move_map` keeps
    /// apart until then
    void skip(const ast_expr_t* expr, OptId<MoveMapId>& maybe_move_map) {
        solver.skip_operand(expr, maybe_move_map.as_id(), !map);
        if (!map) {
            map = &maybe_move_map;
            outer_map = maybe_move_map;
            maybe_move_map = solver.get_context().make_persistent_move_map(maybe_move_map);
        }
    }

    void release() {
        for (const auto& operand : held) {
            solver.release_operand(operand);
        }
        held.clear();
        if (map) {
            solver.finish_skipping();
            *std::exchange(map, nullptr) = outer_map;
        }
    }
};

/// nothing can exit early at compt
template <> class HeldOperands<ComptExprSolver> {
  public:
    explicit HeldOperands(ComptExprSolver&) {}
    [[nodiscard]] ExecId hold(ExecId eid, const ast_expr_t* = nullptr) { return eid; }
    void skip(const ast_expr_t*, OptId<MoveMapId>&) {}
    void release() {}
};

[[nodiscard]] static inline OptId<TypeId> usable_into_tid(Context& context,
                                                          OptId<TypeId> maybe_into_tid) {
    if (maybe_into_tid.empty()
        || TypeTransformer<TypeContainsVar>{context}(maybe_into_tid.as_id())) {
        return {};
    }
    return maybe_into_tid;
}

[[nodiscard]] static inline OptId<DefId>
try_instance_from_into_type(Context& context, DefId generic_did, OptId<TypeId> maybe_into_tid) {
    const auto maybe_tid = usable_into_tid(context, maybe_into_tid);
    if (maybe_tid.empty()) {
        return {};
    }
    const Type& into_ty = context.type(maybe_tid.as_id());
    const Def& generic_def = context.def(generic_did);
    OptId<DefId> maybe_instance_did{};
    OptId<CanonicalGenericArgsIdMapId> maybe_map_id{};
    if (generic_def.holds<DefGenericVariant>() && into_ty.holds<TypeVariant>()) {
        maybe_instance_did = into_ty.as<TypeVariant>().def_id;
        maybe_map_id = generic_def.as<DefGenericVariant>().generics_args_to_concrete_defs_map;
    } else if (generic_def.holds<DefGenericStruct>() && into_ty.holds<TypeStruct>()) {
        maybe_instance_did = into_ty.as<TypeStruct>().def_id;
        maybe_map_id = generic_def.as<DefGenericStruct>().generics_args_to_concrete_defs_map;
    } else {
        return {};
    }
    const DefId instance_did = maybe_instance_did.as_id();
    const auto maybe_gen_args = context.search_for_gen_args_for_def(instance_did);
    if (maybe_gen_args.empty()) {
        return {};
    }
    const auto maybe_match = context.generic_args_map(maybe_map_id.as_id())
                                 .at(context.canonical_gen_args(maybe_gen_args.as_id()));
    if (maybe_match.empty() || maybe_match.as_id() != instance_did) {
        return {};
    }
    return instance_did;
}

/// the start of a compt range, where an integer literal takes the end's type, as it would if the
/// end weren't compt
[[nodiscard]] static inline ExecId literal_range_start_as_end(Context& ctx, const ast_expr_t* expr,
                                                              binary_op op, ExecId start,
                                                              ExecId end) {
    const ast_expr_t* start_expr = expr->expr.binary.lhs;
    if ((op != binary_op::range_exclusive && op != binary_op::range_inclusive)
        || start_expr->type != AST_EXPR_LITERAL
        || start_expr->expr.literal.tkn->type != TOK_UINT_LIT
        || !ctx.exec(end).holds<ExecConst>()) {
        return start;
    }
    const auto end_tid = ctx.type_for_builtin(ctx.exec(end).as<ExecConst>().type_builtin());
    return ctx.try_convert_to(start, end_tid).get_or(start);
}

[[nodiscard]] static inline std::optional<hir::ExecConst>
solve_expr_literal(Context& ctx, FileId fid, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_LITERAL);
    const token_t* tkn = expr->expr.literal.tkn;
    std::optional<ExecConst> maybe_value{};
    switch (tkn->type) {
    case TOK_CHAR_LIT:
        maybe_value = ExecConst{tkn->val.character};
        break;
    // try as i32 if possible
    case TOK_INT_LIT: {
        maybe_value = ExecConst{tkn->val.signed_integral};
        auto maybe_signed = maybe_value->try_safe_convert_to(builtin_type::i32);
        if (maybe_signed.has_value()) {
            maybe_value = maybe_signed;
        }
    } break;
        // try as i32 and then i64 if possible
    case TOK_UINT_LIT: {
        maybe_value = ExecConst{tkn->val.unsigned_integral};
        auto maybe_signed = maybe_value->try_safe_convert_to(builtin_type::i32);
        if (maybe_signed.has_value()) {
            maybe_value = maybe_signed;
        } else {
            maybe_signed = maybe_value->try_safe_convert_to(builtin_type::i64);
            if (maybe_signed.has_value()) {
                maybe_value = maybe_signed;
            }
        }
        break;
    }
    case TOK_FLOAT_LIT:
        maybe_value = ExecConst{tkn->val.floating};
        break;
    case TOK_STR_LIT:
        maybe_value = ExecConst{ctx.symbol_id_for_str_lit_tkn(tkn, fid)};
        break;
    case TOK_BOOL_LIT_FALSE:
        maybe_value = ExecConst{false};
        break;
    case TOK_BOOL_LIT_TRUE:
        maybe_value = ExecConst{true};
        break;
    case TOK_NULL_LIT:
        maybe_value = ExecConst{nullptr};
        break;
    default:
        std::unreachable();
        break;
    }

    return maybe_value;
}

[[nodiscard]] inline TypeId fn_ptr_tid_for(Context& context, DefId func_did) {
    if (const auto cached = context.def(func_did).as<DefFunction>().maybe_cached_fn_ptr_tid) {
        return cached.as_id();
    }
    const DefFunction& func_def = context.def(func_did).as<DefFunction>();
    const TypeId fn_ptr_tid = context.emplace_type(
        TypeFnPtr{.param_types = func_def.param_types, .return_type = func_def.return_type},
        Span::generated(), false);
    context.def(func_did).as<DefFunction>().maybe_cached_fn_ptr_tid = fn_ptr_tid;
    return fn_ptr_tid;
}

/// explicit generic args followed by the deduced rest
[[nodiscard]] inline GenericArgIdSliceId with_explicit_gen_args(Context& context,
                                                                IdSlice<GenericArgId> explicit_args,
                                                                IdSlice<GenericArgId> deduced) {
    llvm::SmallVector<GenericArgId> all_args{};
    for (auto idx = explicit_args.begin(); idx != explicit_args.end(); ++idx) {
        all_args.push_back(context.gen_arg_id(idx));
    }
    for (auto idx = deduced.begin(); idx != deduced.end(); ++idx) {
        all_args.push_back(context.gen_arg_id(idx));
    }
    return context.emplace_generic_arg_id_slice(context.freeze_id_vec(all_args));
}

[[nodiscard]] inline ExecId emplace_fn_ptr_exec(Context& context, DefId func_did, Span span) {
    if (context.def(func_did).as<DefFunction>().requires_unmet) {
        const Def& func = context.def(func_did);
        const auto maybe_msg = func.as<DefFunction>().requires_msg;
        const auto d0
            = maybe_msg.has_value()
                  ? context.emplace_custom_error(span, maybe_msg.as_id())
                  : context.emplace_diagnostic_with_message_value(
                        span, diag_code::is_unavailable_since_its_requires_clause_is_false,
                        diag_type::error, DiagnosticSymbolBeforeMessage{.sid = func.name});
        const auto d1 = context.emplace_diagnostic(
            Span{context, func.span.file_id,
                 context.def_ast_node(func_did)->stmt.fn_decl->requires_clause.cond},
            diag_code::requires_clause_is_false, diag_type::note);
        context.link_diagnostic(d0, d1);
    }
    return context.emplace_compt_exec(
        ExecFnPtr{.func_def_id = func_did, .fn_ptr_tid = fn_ptr_tid_for(context, func_did)}, span);
}

[[nodiscard]] static inline OptId<DefId> try_variant_from_into_type(Context& context,
                                                                    DefVisitor& def_visitor,
                                                                    OptId<TypeId> maybe_into_tid) {
    const auto maybe_tid = usable_into_tid(context, maybe_into_tid);
    if (maybe_tid.empty() || !context.type(maybe_tid.as_id()).holds<TypeVariant>()) {
        return {};
    }
    const DefId variant_did
        = def_visitor.visit_as_dependent(context.type(maybe_tid.as_id()).as<TypeVariant>().def_id);
    if (!context.def(variant_did).holds<DefVariant>()) {
        return {};
    }
    return variant_did;
}

[[nodiscard]] static inline OptId<DefId> try_variant_field_in(Context& context,
                                                              DefVisitor& def_visitor,
                                                              DefId variant_did,
                                                              SymbolId field_sid) {
    const auto maybe_field_did
        = context.look_up_local_type(context.scope_for_def(variant_did), field_sid);
    if (maybe_field_did.empty()
        || !context.def(def_visitor.visit_as_dependent(maybe_field_did.as_id()))
                .holds<DefVariantField>()) {
        return {};
    }
    return maybe_field_did;
}

static inline void diag_undeclared_with_into_variant_note(Context& context, ScopeId scope,
                                                          Span span, IdSlice<SymbolId> sid_slice,
                                                          OptId<DefId> maybe_variant_did) {
    DiagLinker dl{context};
    dl.link(context.report_use_of_undeclared(scope, scope_kind::variable, sid_slice, span,
                                             {.or_variant_field = true}));
    if (maybe_variant_did.has_value()) {
        dl.link(context.emplace_diagnostic(
            span, diag_code::is_not_a_variation_of_variant, diag_type::note,
            DiagnosticSymbolBeforeAndAfterMessage{
                .before_sid = context.symbol_id(sid_slice.last_elem()),
                .after_sid = context.def(maybe_variant_did.as_id()).name},
            DiagnosticInfoNoPreview{}));
    }
}

[[nodiscard]] static inline OptId<DefId>
try_generic_variant_field_alias(Context& context, DefVisitor& def_visitor, ScopeId scope,
                                IdSlice<SymbolId> sid_slice) {
    if (sid_slice.len() != 1) {
        return {};
    }
    const SymbolId sid = context.symbol_id(sid_slice.begin());
    if (context.look_up_variable(scope, sid).has_value()) {
        return {};
    }
    const auto maybe_did = context.look_up_type(scope, sid);
    if (maybe_did.empty()
        || !context.def(def_visitor.visit_as_dependent(maybe_did.as_id()))
                .holds<DefGenericVariantField>()) {
        return {};
    }
    return maybe_did;
}

[[nodiscard]] static inline OptId<DefId>
try_generic_type_prefix(Context& context, DefVisitor& def_visitor, ScopeId scope,
                        IdSlice<SymbolId> sid_slice, Span span) {
    if (sid_slice.len() < 2) {
        return {};
    }
    const auto maybe_did = context.look_up_scoped_type(
        scope, sid_slice.sub_slice_n(sid_slice.len() - 1), span, &def_visitor);
    if (maybe_did.empty()) {
        return {};
    }
    return def_visitor.visit_as_dependent(maybe_did.as_id());
}

[[nodiscard]] static inline OptId<DefId>
resolve_generic_variant_field_alias(Context& context, DefVisitor& def_visitor, DefId alias_did,
                                    OptId<GenericArgIdSliceId> maybe_gen_args,
                                    OptId<TypeId> maybe_into_tid, Span span) {
    const DefId variant_did = context.def(alias_did).as<DefGenericVariantField>().generic_variant;
    const OptId<DefId> maybe_instance
        = maybe_gen_args.has_value()
              ? context.try_generic_instantiation(def_visitor, variant_did, maybe_gen_args.as_id(),
                                                  span)
              : try_instance_from_into_type(context, variant_did, maybe_into_tid);
    if (maybe_instance.empty()) {
        if (maybe_gen_args.empty()) {
            const SymbolId variant_name = context.def(variant_did).name;
            const auto d0 = context.emplace_diagnostic_with_message_value(
                span, diag_code::cannot_deduce_generic_parameters_for_variant, diag_type::error,
                DiagnosticSymbolAfterMessage{.sid = variant_name});
            const auto d1 = context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(variant_did), diag_code::declared_here_as_generic,
                diag_type::note, DiagnosticSymbolBeforeMessage{.sid = variant_name});
            context.link_diagnostic(d0, d1);
        }
        return {};
    }
    const DefId instance_did = def_visitor.visit_as_dependent(maybe_instance.as_id());
    return context.look_up_local_type(context.scope_for_def(instance_did),
                                      context.def(alias_did).name);
}

template <compt_or_runtime C>
[[nodiscard]] static inline OptId<ExecId>
handle_any_id_impl(Context& context, DefVisitor& def_visitor, FileId fid, ScopeId scope,
                   token_ptr_slice_t id_slice, OptId<GenericArgIdSliceId> maybe_gen_args,
                   OptId<TypeId> maybe_into_tid = {}, bool keep_compt_variable = false) {

    const auto sid_slice = context.symbol_slice(id_slice);
    const Span expr_span{context, fid, id_slice};
    OptId<DefId> maybe_did{};

    if (const auto maybe_alias_did
        = try_generic_variant_field_alias(context, def_visitor, scope, sid_slice)) {
        maybe_did
            = resolve_generic_variant_field_alias(context, def_visitor, maybe_alias_did.as_id(),
                                                  maybe_gen_args, maybe_into_tid, expr_span);
    } else if (maybe_gen_args.empty()) {
        maybe_did = context.look_up_scoped_variable(scope, sid_slice, expr_span, &def_visitor);
        // the expected type's args come before any defaults
        if (const auto maybe_prefix_did
            = maybe_did.empty()
                  ? try_generic_type_prefix(context, def_visitor, scope, sid_slice, expr_span)
                  : OptId<DefId>{}) {
            if (const auto maybe_instance
                = try_instance_from_into_type(context, maybe_prefix_did.as_id(), maybe_into_tid)) {
                maybe_did = try_variant_field_in(context, def_visitor, maybe_instance.as_id(),
                                                 context.symbol_id(sid_slice.last_elem()));
            }
        }
        // try to look up scoped type if needed so we can find variant fields
        if (maybe_did.empty()) {
            maybe_did = context.look_up_scoped_type(scope, sid_slice, expr_span, &def_visitor);
        }
        if (maybe_did.empty() && sid_slice.len() == 1) {
            const SymbolId sid = context.symbol_id(sid_slice.begin());
            const auto maybe_variant_did
                = try_variant_from_into_type(context, def_visitor, maybe_into_tid);
            if (maybe_variant_did.has_value()) {
                maybe_did
                    = try_variant_field_in(context, def_visitor, maybe_variant_did.as_id(), sid);
            }
            if (maybe_did.empty()) {
                diag_undeclared_with_into_variant_note(context, scope, expr_span, sid_slice,
                                                       maybe_variant_did);
            }
        } else if (maybe_did.empty()) {
            context.report_use_of_undeclared(scope, scope_kind::variable, sid_slice, expr_span,
                                             {.or_variant_field = true});
        }
    } else {
        const HirSize prior_diag_cnt = context.diagnostic_count();

        Span span = Span::combine(expr_span, context.span_for_gen_args(maybe_gen_args.as_id()));

        maybe_did = context.look_up_scoped_variable_generic(def_visitor, scope, sid_slice, span,
                                                            maybe_gen_args.as_id());

        // try to look up scoped type if needed so we can find variant fields
        if (maybe_did.empty()) {
            maybe_did = context.look_up_scoped_type_generic(def_visitor, scope, sid_slice, span,
                                                            maybe_gen_args.as_id());
        }

        const HirSize post_diag_cnt = context.diagnostic_count();

        // if no other issue and we just legit didn't find, then make sure to report, since
        // that means just straight up didn't find anything
        if (maybe_did.empty() && prior_diag_cnt == post_diag_cnt) {
            context.report_use_of_undeclared(scope, scope_kind::variable, sid_slice, expr_span,
                                             {.or_variant_field = true});
        }
    }
    if (maybe_did.empty()) {
        return {}; // some issue
    }
    const DefId did = maybe_did.as_id();
    const Def& def = context.def(def_visitor.visit_as_dependent(did));

    if (def.holds<DefVariable>()) {

        if (!def.statik && def.parent
            && context.def(def.parent.as_id()).holds_any_of<DefStruct, DefUnion>()) {
            auto d0 = context.emplace_diagnostic(
                expr_span,
                diag_code::cannot_access_non_static_member_without_accessing_thru_an_instance,
                diag_type::error);
            auto d1 = context.emplace_diagnostic_with_message_value(
                def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def.name});
            context.link_diagnostic(d0, d1);
            return {};
        }

        if (C == compt_or_runtime::compt) {

            if (!def.compt) {
                auto d0 = context.emplace_diagnostic(
                    expr_span, diag_code::cannot_resolve_at_compt, diag_type::error,
                    DiagnosticSubCode{.sub_code = diag_code::is_not_a_compile_time_constant});
                auto d1 = context.emplace_diagnostic_with_message_value(
                    def.span, diag_code::declared_here_without_compt, diag_type::note,
                    DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice});
                context.link_diagnostic(d0, d1);
                return std::nullopt;
            }

            if (!def.as<DefVariable>().compt_value.has_value()) {
                return {}; // poisoned
            }
        }

        // if def is compt and not poisoned (has a compt value)
        if (def.compt && def.as<DefVariable>().compt_value.has_value()) {
            if (keep_compt_variable) {
                return context.emplace_exec(
                    ExecVariable{.def_id = did, .type_id = def.as<DefVariable>().type_id},
                    expr_span);
            }
            // right thing, we good for anything that's compt/runtime eval + compt
            // (make new exec w/ same val since we need to update the span loc!)
            auto orig_exec = context.exec(def.as<DefVariable>().compt_value.as_id());
            return context.emplace_compt_exec(orig_exec.value, expr_span);
        }
        // handle runtime
        const auto tid = def.as<DefVariable>().type_id;
        // a variable whose type still contains `var` (e.g. the each var of a for-in over a
        // non-iterable) never got its type inferred, so it's poisoned
        if (TypeTransformer<TypeContainsVar>{context}(tid)) {
            return {}; // poisoned
        }

        const bool mut_ref
            = context.type(tid).holds<TypeRef>() && context.ref_is_mut(context.type(tid));

        const auto variable_exec
            = context.emplace_exec(ExecVariable{.def_id = did, .type_id = tid}, expr_span);
        // try auto-dereference
        if (context.type(tid).holds<TypeRef>()) {
            return context.emplace_exec(ExecDeref{.dereferenced = variable_exec, .mut = mut_ref},
                                        expr_span);
        }
        return variable_exec;
    }
    // we hit a def corresponding to a function, so a compt function pointer is quite
    // helpful here.
    if (def.holds<DefFunction>()) {
        return emplace_fn_ptr_exec(context, did, expr_span);
    }

    if (def.holds<DefVariantField>()) {

        const DefVariantField var_field = def.as<DefVariantField>();

        if (var_field.members.len() != 0) {
            context.emplace_diagnostic_with_message_value(
                expr_span, diag_code::only_message_value_is_meaningful, diag_type::error,
                DiagnosticVariantInitExpectedButGotNumArgs{
                    .variant_field_name = def.name,
                    .expected_sid = context.symbol_id(std::to_string(var_field.members.len())),
                    .got_sid = context.symbol_id(std::to_string(0))});
            return {};
        }
        ExecId payload = context.emplace_compt_exec(
            ExecVariantFieldInit{.member_inits = {}, .variant_field_def_id = did}, expr_span);
        return context.emplace_compt_exec(ExecVariantInit{.payload_init = payload,
                                                          .variant_def_id = def.parent.as_id(),
                                                          .active_member_idx = def.member_idx},
                                          expr_span);
    }
    DiagLinker dl{context};
    if constexpr (C == compt_or_runtime::compt) {
        dl.link(context.emplace_diagnostic(
            expr_span, diag_code::is_not_a_variable, diag_type::error,
            DiagnosticSubCode{.sub_code = diag_code::is_not_a_compile_time_constant}));
        dl.link(context.emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice}));
    } else {
        dl.link(context.emplace_diagnostic_with_message_value(
            expr_span, diag_code::is_not_a_variable, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
        dl.link(context.emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice}));
    }
    return {};
}

// a non-empty MoveMapId has to be passed in for a RuntimeSolver solver
template <IsExprSolver Solver>
[[nodiscard]] static inline OptId<ExecId>
handle_struct_or_union_init_impl(Solver& solver, FileId fid, ScopeId scope,
                                 OptId<MoveMapId> maybe_move_map, const ast_expr_t* expr,
                                 OptId<TypeId> into_tid) {
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();
    Span expr_span{context, fid, expr};
    auto id_slice = expr->expr.struct_init.id;

    OptId<DefId> maybe_struct_did{};
    OptId<ExecId> maybe_eid{};

    if (id_slice.len == 0) {
        if (into_tid.empty() || context.type(into_tid.as_id()).holds<TypeVar>()) {
            auto d0 = context.emplace_diagnostic(
                expr_span, diag_code::cannot_infer_type_for_initializer, diag_type::error);
            auto d1 = context.emplace_diagnostic(
                expr_span,
                diag_code::explicitly_specify_the_type_by_providing_its_name_before_the_braces,
                diag_type::help);
            context.link_diagnostic(d0, d1);
            return {};
        }
        maybe_struct_did = context.try_def_for_type(into_tid.as_id());
        // it may not be resolved yet, e.g. when nested in a generic instance
        if (maybe_struct_did.has_value()) {
            maybe_struct_did = def_visitor.visit_as_independent(maybe_struct_did.as_id());
        }
        if (maybe_struct_did.has_value()
            && context.def(maybe_struct_did.as_id()).template holds<DefUnion>()) {
            return solve_union_init(solver, fid, scope, maybe_move_map, maybe_struct_did.as_id(),
                                    expr);
        }
    } else {
        auto sid_slice = context.symbol_slice(expr->expr.struct_init.id);
        Span id_span{context, fid, id_slice};
        OptId<DefId> maybe_did{};
        if (!expr->expr.struct_init.is_generic) {
            maybe_did = context.look_up_scoped_type(scope, sid_slice, id_span, &def_visitor);
        } else {
            const auto maybe_generic_args
                = solver.lower_generic_args(fid, scope, expr->expr.struct_init.generic_args, false);
            if (maybe_generic_args.empty()) {
                return {}; // poisoned
            }
            maybe_did = context.look_up_scoped_type_generic(def_visitor, scope, sid_slice, id_span,
                                                            maybe_generic_args.as_id());
        }

        if (maybe_did.empty()) {
            context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, id_span);
            return std::nullopt;
        }

        const auto did = def_visitor.visit_as_dependent(maybe_did.as_id());

        // try as union
        auto maybe_union_def = context.ensure_union_def(did);
        if (maybe_union_def.has_value()) {
            return solve_union_init(solver, fid, scope, maybe_move_map, maybe_union_def.as_id(),
                                    expr);
        }

        maybe_struct_did = context.ensure_struct_def(did);

        if (maybe_struct_did.empty()) {
            const Def& def = context.def(did);
            // check for raw use of generic struct
            if (def.generic) {
                if (!expr->expr.struct_init.is_generic
                    && (context.deduction_guide_for_def(did).has_value()
                        || try_instance_from_into_type(context, did, into_tid).has_value())) {
                    return solve_deduced_struct_init(solver, fid, scope, maybe_move_map, did, expr,
                                                     into_tid);
                }
                // bare means all defaults
                if (const auto maybe_inst = context.try_all_defaults_instance(
                        solver.get_def_visitor(), did, Span{context, fid, id_slice})) {
                    if (maybe_inst->empty()) {
                        return {};
                    }
                    maybe_struct_did = context.ensure_struct_def(maybe_inst->as_id());
                } else {
                    auto d0 = context.emplace_diagnostic_with_message_value(
                        Span{context, fid, id_slice}, diag_code::raw_use_of_generic_type,
                        diag_type::error,
                        DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice});
                    auto d1 = context.emplace_diagnostic(context.name_span_for_def(did),
                                                         diag_code::declared_here_as_generic,
                                                         diag_type::note);
                    context.link_diagnostic(d0, d1);
                    return {};
                }
            } else {
                auto d0 = context.emplace_diagnostic_with_message_value(
                    Span{context, fid, id_slice}, diag_code::not_a_struct, diag_type::error,
                    DiagnosticIdentifierBeforeMessage{.sid_slice = sid_slice});
                auto d1 = context.emplace_diagnostic(def.span, diag_code::declared_here,
                                                     diag_type::note);
                context.link_diagnostic(d0, d1);
                return {};
            }
        }
    }

    if (maybe_struct_did.empty()
        || !context.def(maybe_struct_did.as_id()).template holds<DefStruct>()) {
        return {};
    }
    DefId struct_did = maybe_struct_did.as_id();
    maybe_eid = solve_struct_init(solver, fid, scope, maybe_move_map, struct_did, expr, into_tid);
    return maybe_eid;
}

template <IsExprSolver Solver>
[[nodiscard]] static inline OptId<ExecId>
solve_union_init(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                 DefId union_did, const ast_expr_t* expr) {

    static constexpr bool is_compt_eval = std::is_same_v<Solver, ComptExprSolver>;
    Context& context = solver.get_context();

    assert(context.def(union_did).template holds<DefUnion>());

    const auto member_dids = context.def(union_did).template as<DefUnion>().ordered_members;
    auto sid_slice = context.symbol_slice(expr->expr.struct_init.id);
    const ast_slice_of_exprs_t init_slice = expr->expr.struct_init.member_inits;

    if (init_slice.len > 1) {
        Span mem_span{context, fid, init_slice.start[0]->first,
                      init_slice.start[init_slice.len - 1]->last};
        auto d0 = context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::too_many_initializers_for_union, diag_type::error,
            DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice});
        auto d1 = context.emplace_diagnostic(
            mem_span, diag_code::union_initializers_must_only_set_one_field, diag_type::note);
        context.link_diagnostic(d0, d1);
        return {};
    }
    if (init_slice.len < 1) {
        auto d0 = context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::too_few_inits_for_union, diag_type::error,
            DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice});
        auto d1 = context.emplace_diagnostic(Span{context, fid, expr},
                                             diag_code::union_initializers_must_only_set_one_field,
                                             diag_type::note);
        context.link_diagnostic(d0, d1);
        return {};
    }

    const ast_expr_t* member_init = expr->expr.struct_init.member_inits.start[0];
    if (member_init->type != AST_EXPR_STRUCT_MEMBER_INIT) {
        return {};
    }
    SymbolId member_name = context.symbol_id(member_init->expr.struct_member_init.id);
    OptId<DefId> maybe_match = context.linear_name_match_in_def_slice(member_dids, member_name);
    if (maybe_match.empty()) {
        auto d0 = context.emplace_diagnostic(
            Span{context, fid, member_init->expr.struct_member_init.id},
            diag_code::does_not_name_a_field_of_union, diag_type::error,
            DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice},
            DiagnosticSubCode{.sub_code = diag_code::use_of_undeclared_identifier});
        auto d1 = context.emplace_diagnostic_with_message_value(
            context.def(union_did).span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolAfterMessage{.sid = context.def(union_did).name});
        context.link_diagnostic(d0, d1);
        return {};
    }
    DefId matched_did = maybe_match.as_id();
    if (!context.def(solver.get_def_visitor().visit_as_transparent(matched_did))
             .template holds<DefVariable>()) {
        return {}; // poisoned
    }
    TypeId needed_tid = context.def(matched_did).template as<DefVariable>().type_id;
    OptId<ExecId> maybe_val = solve_expr_helper(
        solver, fid, scope, maybe_move_map, member_init->expr.struct_member_init.value, needed_tid);
    if (maybe_val.empty()) {
        return {}; // poisoned
    }
    return context.emplace_exec(
        ExecUnionInit{
            .member_init = maybe_val.as_id(),
            .union_def_id = union_did,
            .active_member_idx = context.def(matched_did).member_idx,
        },
        Span{context, fid, expr},
        /*should_be_compt=*/is_compt_eval || context.exec(maybe_val.as_id()).compt);
}

/// the slice type an array of from_tid converts to when headed into into_tid, if it can
[[nodiscard]] inline OptId<TypeId> array_to_slice_tid(Context& context, TypeId from_tid,
                                                      TypeId into_tid) {
    const Type& from_ty = context.type(from_tid);
    const Type& into_ty = context.type(into_tid);
    if (!from_ty.holds<TypeArr>() || !into_ty.holds<TypeSlice>()) {
        return {};
    }
    const TypeId slice_tid = context.emplace_type(TypeSlice{.inner = from_ty.as<TypeArr>().inner},
                                                  into_ty.span, false);
    if (!context.assignable_and_inferable_from_type_to(slice_tid, into_tid)) {
        return {};
    }
    return slice_tid;
}

/// views base_eid (an array or slice) as slice_tid, optionally narrowed by an ExecRange
[[nodiscard]] inline OptId<ExecId> emplace_slice(Context& context, ExecId base_eid,
                                                 OptId<ExecId> maybe_range_eid, TypeId slice_tid,
                                                 Span span) {
    const auto maybe_base_tid = context.infer_type_from_exec(base_eid);
    if (maybe_base_tid.empty()) {
        return {};
    }
    // an array slice views the array's own storage, so the array must outlive it like a borrow
    if (context.type(maybe_base_tid.as_id()).holds<TypeArr>()) {
        const Exec& base = context.exec(base_eid);
        if (!context.is_lvalue(base_eid) && !base.compt) {
            context.emplace_diagnostic(base.span, diag_code::cannot_borrow_temporary_value,
                                       diag_type::error);
            return {};
        }
        if (context.type(context.type(slice_tid).as<TypeSlice>().inner).mut) {
            context.mark_as_mutated(base_eid);
        }
    }
    return context.emplace_exec(
        ExecSlice{.base = base_eid, .range = maybe_range_eid, .slice_tid = slice_tid}, span);
}

/// `implicit` variant fields: wraps `eid` into the sole `implicit` field of `into_tid`'s variant
/// whose member it is assignable to. returns empty when no field (or more than one) fits
template <typename Consume = std::identity>
[[nodiscard]] OptId<ExecId> try_implicit_variant_wrap(Context& context, ExecId eid, TypeId into_tid,
                                                      Consume&& consume = {}) {
    const Type& into_ty = context.type(into_tid);
    if (!into_ty.holds<TypeVariant>()) {
        return {};
    }
    const DefId variant_did = into_ty.as<TypeVariant>().def_id;
    if (!context.def(variant_did).holds<DefVariant>()) {
        return {};
    }
    const auto fields = context.def(variant_did).as<DefVariant>().ordered_members;
    OptId<ExecId> maybe_member_eid{};
    OptId<DefId> maybe_field_did{};
    for (auto didx = fields.begin(); didx != fields.end(); ++didx) {
        const DefId field_did = context.def_id(didx);
        const auto maybe_field = context.def(field_did).try_as<DefVariantField>();
        if (!maybe_field || !maybe_field->implicit) {
            continue;
        }
        const TypeId member_tid
            = context.def(maybe_field->members.get(0)).as<DefVariable>().type_id;
        ExecId member_eid = eid;
        if (context.exec(eid).holds<ExecConst>()) {
            if (const auto maybe_conv = context.try_convert_to(eid, member_tid)) {
                member_eid = maybe_conv.as_id();
            }
        }
        const auto maybe_tid = context.infer_type_from_exec(member_eid);
        if (maybe_tid.empty()
            || !context.assignable_and_inferable_from_type_to(maybe_tid.as_id(), member_tid)) {
            continue;
        }
        if (maybe_field_did.has_value()) {
            return {}; // ambiguous
        }
        maybe_member_eid = member_eid;
        maybe_field_did = field_did;
    }
    if (maybe_field_did.empty()) {
        return {};
    }
    maybe_member_eid = consume(maybe_member_eid.as_id());
    if (maybe_member_eid.empty()) {
        return {};
    }
    const Exec& member = context.exec(maybe_member_eid.as_id());
    const Span span = member.span;
    const bool compt = member.compt;
    llvm::SmallVector<ExecId, 1> member_init_vec{maybe_member_eid.as_id()};
    const ExecId field_init = context.emplace_exec(
        ExecVariantFieldInit{.member_inits = context.freeze_id_vec(member_init_vec),
                             .variant_field_def_id = maybe_field_did.as_id()},
        span, compt);
    return context.emplace_exec(
        ExecVariantInit{.payload_init = field_init,
                        .variant_def_id = variant_did,
                        .active_member_idx = context.def(maybe_field_did.as_id()).member_idx},
        span, compt);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> check_solved_exec_against(Context& context, ExecId eid,
                                                      TypeId into_tid) {
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        into_tid = context.try_decay(into_tid);
        const Exec& exec = context.exec(eid);
        const Type& into_ty = context.type(into_tid);
        if (exec.is_list() && into_ty.holds<TypeSlice>()) {
            const auto maybe_elem_tid = exec.list_elem_tid();
            if (maybe_elem_tid.empty()
                || context.assignable_and_inferable_from_type_to(maybe_elem_tid.as_id(),
                                                                 into_ty.as<TypeSlice>().inner)) {
                return eid;
            }
        }
    }
    if (context.exec(eid).holds<ExecConst>()) {
        if (const auto maybe_conv = context.try_convert_to(eid, into_tid)) {
            eid = maybe_conv.as_id();
        }
    }
    const auto maybe_tid = context.infer_type_from_exec(eid);
    if (maybe_tid.empty()) {
        return {};
    }
    if constexpr (!std::same_as<Solver, ComptExprSolver>) {
        if (const auto maybe_slice_tid = array_to_slice_tid(context, maybe_tid.as_id(), into_tid)) {
            return emplace_slice(context, eid, {}, maybe_slice_tid.as_id(), context.exec(eid).span);
        }
    }
    if (!context.assignable_and_inferable_from_type_to(maybe_tid.as_id(), into_tid)) {
        if (const auto maybe_wrapped = try_implicit_variant_wrap(context, eid, into_tid)) {
            return maybe_wrapped;
        }
        context.emplace_diagnostic_with_message_value(
            context.exec(eid).span, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = maybe_tid.as_id(), .to = into_tid});
        return {};
    }
    return eid;
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_deduced_struct_init(Solver& solver, FileId fid, ScopeId scope,
                                                      OptId<MoveMapId> maybe_move_map,
                                                      DefId generic_did, const ast_expr_t* expr,
                                                      OptId<TypeId> into_tid) {
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();
    const ast_slice_of_stmts_t fields = context.def_ast_node(generic_did)->stmt.struct_decl.fields;
    const ast_slice_of_exprs_t init_slice = expr->expr.struct_init.member_inits;

    llvm::SmallVector<OptId<ExecId>> presolved(init_slice.len);
    OptId<DefId> maybe_instance = try_instance_from_into_type(context, generic_did, into_tid);
    OptId<GenericArgIdSliceId> maybe_gen_args{};
    const auto maybe_guide = context.deduction_guide_for_def(generic_did);

    if (maybe_instance.empty() && maybe_guide.has_value()) {
        llvm::SmallVector<OptId<TypeId>> tids_by_field(fields.len);
        const auto steps = deduction_steps_by_arg(context, maybe_guide.as_id(), fields.len);
        HeldOperands held{solver};
        for (size_t i = 0; i < init_slice.len; ++i) {
            const ast_expr_t* init = init_slice.start[i];
            if (init->type != AST_EXPR_STRUCT_MEMBER_INIT) {
                continue;
            }
            const SymbolId init_sid = context.symbol_id(init->expr.struct_member_init.id);
            for (size_t f = 0; f < fields.len; ++f) {
                const ast_stmt_t* field = try_unravel_instance_fields(fields.start[f]);
                if (!field || tids_by_field[f].has_value()) {
                    continue;
                }
                const bool is_decl = field->type == AST_STMT_VAR_DECL;
                if (context.symbol_id(is_decl ? field->stmt.var_decl.name
                                              : field->stmt.var_init_decl.name)
                    != init_sid) {
                    continue;
                }
                OptTombId<TypeId> maybe_tid{};
                if (f >= steps.size() || steps[f].empty()) {
                    maybe_tid = try_param_type_mid_deduction(
                        context, def_visitor, generic_did, maybe_guide.as_id(), {},
                        is_decl ? field->stmt.var_decl.type : field->stmt.var_init_decl.type,
                        tids_by_field);
                    if (maybe_tid.is_tomb()) {
                        return {};
                    }
                    if (maybe_tid.empty()) {
                        held.skip(init->expr.struct_member_init.value, maybe_move_map);
                        break;
                    }
                }
                const auto maybe_eid
                    = solve_expr_helper(solver, fid, scope, maybe_move_map,
                                        init->expr.struct_member_init.value, maybe_tid.as_opt());
                if (maybe_eid.empty()) {
                    return {};
                }
                tids_by_field[f] = solver.infer_type_from_exec(maybe_eid.as_id());
                presolved[i] = held.hold(maybe_eid.as_id());
                break;
            }
        }
        held.release();

        maybe_gen_args = try_generic_args_from_deduction_guide(context, solver.get_def_visitor(),
                                                               maybe_guide.as_id(), tids_by_field);
    }
    if (maybe_instance.empty() && maybe_gen_args.empty()) {
        maybe_gen_args = context.try_with_default_gen_args(solver.get_def_visitor(), generic_did,
                                                           {}, Span{context, fid, expr});
    }
    if (maybe_instance.empty() && maybe_gen_args.empty()) {
        const auto d0 = context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::cannot_deduce_generic_parameters_for_struct,
            diag_type::error, DiagnosticSymbolAfterMessage{.sid = context.def(generic_did).name});
        const auto d1 = context.emplace_diagnostic_with_message_value(
            context.name_span_for_def(generic_did), diag_code::declared_here_as_generic,
            diag_type::note, DiagnosticSymbolBeforeMessage{.sid = context.def(generic_did).name});
        context.link_diagnostic(d0, d1);
        return {};
    }

    if (maybe_instance.empty()) {
        maybe_instance = context.try_generic_instantiation(
            def_visitor, generic_did, maybe_gen_args.as_id(), Span{context, fid, expr});
    }
    if (maybe_instance.empty()) {
        return {};
    }
    const OptId<DefId> maybe_struct_did
        = context.ensure_struct_def(def_visitor.visit_as_dependent(maybe_instance.as_id()));
    if (maybe_struct_did.empty()
        || !context.def(maybe_struct_did.as_id()).template holds<DefStruct>()) {
        return {};
    }
    return solve_struct_init(solver, fid, scope, maybe_move_map, maybe_struct_did.as_id(), expr,
                             into_tid, presolved);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_struct_init(Solver& solver, FileId fid, ScopeId scope,
                                              OptId<MoveMapId> maybe_move_map, DefId struct_did,
                                              const ast_expr_t* expr, OptId<TypeId> into_tid,
                                              llvm::ArrayRef<OptId<ExecId>> presolved_inits = {}) {

    static constexpr bool is_compt_eval = std::same_as<Solver, ComptExprSolver>;

    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();
    const auto member_dids = context.ordered_defs_for(struct_did);
    const ast_slice_of_exprs_t init_slice = expr->expr.struct_init.member_inits;

    enum class relative_arity : uint8_t { too_few, same, too_many };

    relative_arity rel_arity = relative_arity::same;
    if (init_slice.len < member_dids.len()) {
        rel_arity = relative_arity::too_few;
    } else if (init_slice.len > member_dids.len()) {
        rel_arity = relative_arity::too_many;
    }

    DiagLinker dl{context};
    BackedInlineIdMap<DefId, ExecId> mem_defs_to_execs{};
    // by member_idx; members whose value failed to solve (already diagnosed, so don't cascade)
    llvm::SmallBitVector poisoned_members(member_dids.len());
    bool cooked = false;
    bool all_compt = true;
    HeldOperands held{solver};
    llvm::SmallVector<DefId> written_order{};
    for (auto i = 0uz; i < init_slice.len; i++) {
        ast_expr_t* member_init_expr = init_slice.start[i];
        if (member_init_expr->type != AST_EXPR_STRUCT_MEMBER_INIT) {
            return {};
        }
        ast_expr_struct_member_init mem_init = member_init_expr->expr.struct_member_init;
        const SymbolId mem_sid = context.symbol_id(mem_init.id);
        Span id_span{context, fid, mem_init.id};
        const OptId<DefId> maybe_mem_did
            = context.look_up_member_var_guarding_hid(struct_did, mem_sid, id_span, scope, dl);
        if (maybe_mem_did.empty()) {
            continue;
        }
        if (context.def(maybe_mem_did.as_id()).statik) {
            dl.link(context.emplace_diagnostic_with_message_value(
                id_span, diag_code::id_does_not_name_a_member_variable_of, diag_type::error,
                DiagnosticSymbolAfterMessage{.sid = context.def(struct_did).name}));
            dl.link(context.emplace_diagnostic_with_message_value(
                context.def(maybe_mem_did.as_id()).span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = mem_sid}));
            continue;
        }
        TypeId mem_tid = context.def(maybe_mem_did.as_id()).as<DefVariable>().type_id;
        OptId<ExecId> maybe_eid
            = (i < presolved_inits.size() && presolved_inits[i].has_value())
                  ? finish_presolved(solver, fid, scope, maybe_move_map, mem_init.value,
                                     presolved_inits[i].as_id(), mem_tid)
                  : solve_expr_helper(solver, fid, scope, maybe_move_map, mem_init.value, mem_tid);
        if (!maybe_eid) {
            poisoned_members.set(context.def(maybe_mem_did.as_id()).member_idx);
            continue;
        }
        const auto maybe_existing = mem_defs_to_execs.at(maybe_mem_did.as_id());
        if (maybe_existing) {
            dl.link(context.emplace_diagnostic_with_message_value(
                id_span, diag_code::reinitialized_struct_member, diag_type::error,
                DiagnosticSymbolAfterMessage{.sid = mem_sid}));
            dl.link(context.emplace_diagnostic(context.exec(maybe_existing.as_id()).span,
                                               diag_code::initialized_here, diag_type::note));
            continue;
        }
        all_compt &= context.exec(maybe_eid.as_id()).compt;
        mem_defs_to_execs.insert(maybe_mem_did.as_id(),
                                 held.hold(maybe_eid.as_id(), mem_init.value));
        written_order.push_back(maybe_mem_did.as_id());
    }
    held.release();

    llvm::SmallVector<ExecId> member_init_execs{};
    for (const auto didx : member_dids) {
        const auto did = context.def_id(didx);
        const Def& def = context.def(def_visitor.visit_as_dependent(did));
        if (!def.template holds<DefVariable>()) {
            return std::nullopt;
        }
        const auto maybe_eid = mem_defs_to_execs.at(did);
        const auto maybe_default_eid = context.def(did).as<DefVariable>().compt_value;
        if (!maybe_eid && maybe_default_eid.is_tomb()) {
            poisoned_members.set(context.def(did).member_idx);
            continue;
        }
        if (!maybe_eid && !maybe_default_eid
            && !poisoned_members.test(context.def(did).member_idx)) {
            cooked = true;
            if (TypeTransformer<TypeContainsVar>{context}(
                    context.def(did).as<DefVariable>().type_id)) {
                continue;
            }
            dl.link(context.emplace_diagnostic_with_message_value(
                Span{context, fid, expr}, diag_code::struct_initializer_does_not_initialize_field,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = context.def(did).name}));
            dl.link(context.emplace_diagnostic_with_message_value(
                Span{context, fid, expr},
                diag_code::does_not_have_a_default_value_so_an_initial_value_is_needed,
                diag_type::note, DiagnosticSymbolBeforeMessage{.sid = context.def(did).name}));
            dl.link(context.emplace_diagnostic(context.def(did).span, diag_code::declared_here,
                                               diag_type::note));
            continue;
        }
        if (maybe_eid) {
            member_init_execs.push_back(maybe_eid.as_id());
        } else if (maybe_default_eid) {
            member_init_execs.push_back(maybe_default_eid.as_id());
            written_order.push_back(did);
        }
    }
    if (rel_arity == relative_arity::too_many) {
        cooked = true;
        dl.link(context.emplace_diagnostic(Span{context, fid, init_slice},
                                           diag_code::too_many_initializers_given_for_struct_init,
                                           diag_type::error));
    }
    if (cooked) {
        context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
            context.def(struct_did).span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{context.def(struct_did).name}));
        return std::nullopt;
    }
    if (poisoned_members.any()) {
        return {};
    }
    // type check before returning here! but only if the into type has a value
    if (into_tid.has_value() && context.type(into_tid.as_id()).template holds<TypeStruct>()) {
        if (auto into_did = context.type(into_tid.as_id()).template as<TypeStruct>().def_id;
            struct_did != into_did) {
            context.emplace_diagnostic(
                Span{context, fid, expr}, diag_code::cannot_convert_value_of_type, diag_type::error,
                DiagnosticTypeToType{
                    .from = context.emplace_type(
                        TypeStruct{
                            .def_id = struct_did,
                            .gen_args_slice = context.search_for_gen_args_for_def(struct_did),
                        },
                        Span{context, fid, expr}, false),
                    .to = into_tid.as_id()},
                DiagnosticNoOtherInfo{});
            return {};
        }
    }

    const bool compt = is_compt_eval || all_compt;
    const bool in_declared_order = std::ranges::is_sorted(
        written_order, {}, [&context](DefId did) { return context.def(did).member_idx; });

    // all good, set the exec
    return context.emplace_exec(
        ExecStructInit{.member_inits = context.freeze_id_vec(member_init_execs),
                       .struct_def_id = struct_did,
                       .written_order = compt || in_declared_order
                                            ? IdSlice<DefId>{}
                                            : context.freeze_id_vec(written_order)},
        Span{context, fid, expr}, compt);
}

/// what an array or slice wants its elems to be
[[nodiscard]] inline OptId<TypeId> list_elem_into_tid(const Context& context,
                                                      OptId<TypeId> maybe_into_tid) {
    return maybe_into_tid.has_value()
                   && context.type(maybe_into_tid.as_id()).holds_any_of<TypeArr, TypeSlice>()
               ? context.type(maybe_into_tid.as_id()).try_inner()
               : OptId<TypeId>{};
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_array_init_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                      const ast_expr_t* expr, OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_ARRAY_INIT);

    static constexpr size_t MAX_COMPT_BYTES = 64 << 20; // since codegen expands these

    Context& context = solver.get_context();
    const Span span{context, fid, expr};
    const ast_expr_array_init_t init = expr->expr.array_init;

    const auto maybe_elem = solve_expr_helper(solver, fid, scope, maybe_move_map, init.elem,
                                              list_elem_into_tid(context, maybe_into_tid));
    const auto maybe_len
        = ComptExprSolver{context, solver.get_def_visitor()}.solve_array_len(fid, scope, init.len);
    if (maybe_elem.empty() || maybe_len.empty()) {
        return {}; // poisoned
    }
    const auto maybe_elem_tid = context.infer_type_from_exec(maybe_elem.as_id());
    if (maybe_elem_tid.empty() || context.type_is_poisoned_aggregate(maybe_elem_tid.as_id())) {
        return {}; // poisoned
    }
    const Exec& elem = context.exec(maybe_elem.as_id());
    const auto len
        = context.exec(maybe_len.as_id()).template as<ExecConst>().template as<uint64_t>();
    if (len > 1 && !context.type_is_copyable(maybe_elem_tid.as_id())) {
        context.emplace_diagnostic_with_message_value(
            elem.span, diag_code::cannot_repeat_value_of_non_copyable_type, diag_type::error,
            DiagnosticTypeAfterMessage{.tid = maybe_elem_tid.as_id()});
        return {};
    }
    const bool compt = std::same_as<Solver, ComptExprSolver> || elem.compt;
    const size_t elem_bytes = context.layout_for_type(maybe_elem_tid.as_id()).width;
    if (compt && len > MAX_COMPT_BYTES / std::max<size_t>(elem_bytes, 1)) {
        context.emplace_diagnostic(span, diag_code::compt_array_init_is_too_large,
                                   diag_type::error);
        return {};
    }
    return context.emplace_exec(ExecArrayInit{.elem = maybe_elem.as_id(),
                                              .len = len,
                                              .elem_type_id = maybe_elem_tid.as_id()},
                                span, compt);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_list_literal_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                        const ast_expr_t* list_expr, OptId<TypeId> maybe_into_type) {
    assert(list_expr->type == AST_EXPR_LIST_LITERAL);

    static constexpr bool is_compt_eval = std::same_as<Solver, ComptExprSolver>;

    Context& context = solver.get_context();

    Span whole_list_span{fid, context.ast(fid).buffer(), list_expr->first, list_expr->last};

    ast_expr_list_literal_t list = list_expr->expr.list_literal;

    ast_slice_of_exprs_t list_slice = list.slice;

    // to properly understand desired type (if there is one)
    const OptId<TypeId> maybe_elem_into_type = list_elem_into_tid(context, maybe_into_type);

    // guard empty
    if (list_slice.len == 0) {
        return context.emplace_exec(
            ExecListLiteral{.elems = IdSlice<ExecId>{}, .elem_type_id = maybe_elem_into_type},
            whole_list_span, /*should_be_compt=*/true);
    }

    llvm::SmallVector<ExecId> elem_execs{};
    HeldOperands held{solver};

    for (HirSize i = 0; i < list_slice.len; ++i) {
        const ast_expr_t* expr = list_slice.start[i];
        OptId<ExecId> maybe_exec
            = solve_expr_helper(solver, fid, scope, maybe_move_map, expr, maybe_elem_into_type);
        if (maybe_exec.empty()) {
            return std::nullopt; // poisoned
        }
        elem_execs.push_back(held.hold(maybe_exec.as_id()));
    }
    held.release();

    IdSlice<ExecId> elem_slice = context.freeze_id_vec(elem_execs);

    OptId<TypeId> maybe_first_type
        = context.infer_type_from_exec(context.exec_id(elem_slice.begin()));

    if (maybe_first_type.empty()) {
        return {}; // poisoned
    }

    // We will now type check this list literal for type-homogeneousness:

    const Exec& first_exec = context.exec(elem_slice.begin());
    TypeId type_for_list = maybe_first_type.as_id();

    bool homo_type = true;
    bool all_compt = true;

    DiagLinker dl{context};

    for (IdIdx<ExecId> eidx = elem_slice.begin(); eidx != elem_slice.end(); eidx++) {
        ExecId eid = context.exec_id(eidx);
        OptId<TypeId> maybe_curr_type = context.infer_type_from_exec(eid);

        if (maybe_curr_type.empty()) {
            return {}; // poisoned
        }

        all_compt &= context.exec(eid).compt;

        TypeId curr_type = maybe_curr_type.as_id();

        if (!context.equivalent_type(curr_type, type_for_list)) {

            const Exec& curr_exec = context.exec(eid);

            // check if it's own first hetero-rodeo, and, if so, emplace the once diagnostic
            // for the whole list before emplacing the per-exec diagnostics
            if (homo_type) {
                dl.link(context.emplace_diagnostic(whole_list_span,
                                                   diag_code::mismatched_types_in_list_literal,
                                                   diag_type::error));
                // say type of first diagnostic this one time
                dl.link(context.emplace_diagnostic_with_message_value(
                    first_exec.span, diag_code::value_is_of_type, diag_type::note,
                    DiagnosticTypeAfterMessage{.tid = type_for_list}));
            }

            homo_type = false;

            dl.link(context.emplace_diagnostic_with_message_value(
                curr_exec.span, diag_code::value_is_of_type, diag_type::note,
                DiagnosticTypeAfterMessage{.tid = curr_type}));
        }
    }

    // list isn't homogeneous, so it's invalid
    if (!homo_type) {
        return {};
    }

    // fine, homogeneous, so return
    return context.emplace_exec(ExecListLiteral{.elems = elem_slice, .elem_type_id = type_for_list},
                                whole_list_span, /*should_be_compt=*/is_compt_eval || all_compt);
}

template <class Solver>
[[nodiscard]] OptId<ExecId>
solve_tuple_init_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                      const ast_expr_t* expr, OptId<TypeId> maybe_into_tid = {}) {
    assert(expr->type == AST_EXPR_TUPLE_INIT);

    const auto exprs = expr->expr.tuple.exprs;

    llvm::SmallVector<ExecId> eid_vec{};

    Context& context = solver.get_context();

    // a tuple into type of the same arity hints each element with its member type
    IdSlice<DefId> into_members{};
    if (const auto maybe_tid = usable_into_tid(context, maybe_into_tid)) {
        const Type& into_ty = context.type(context.try_decay(maybe_tid.as_id()));
        if (into_ty.holds<TypeStruct>() && into_ty.as<TypeStruct>().anonymous) {
            const auto members
                = context.def(into_ty.as<TypeStruct>().def_id).as<DefStruct>().ordered_members;
            if (members.len() == exprs.len) {
                into_members = members;
            }
        }
    }

    bool all_compt = true;
    HeldOperands held{solver};

    for (auto i = 0uz; i < exprs.len; ++i) {
        const OptId<TypeId> elem_into_tid
            = into_members.is_empty() ? OptId<TypeId>{}
                                      : context.def(into_members.get(i)).as<DefVariable>().type_id;
        const auto maybe_eid
            = solve_expr_helper(solver, fid, scope, maybe_move_map, exprs.start[i], elem_into_tid);
        if (maybe_eid.empty()) {
            return {};
        }

        all_compt &= context.exec(maybe_eid.as_id()).compt;

        eid_vec.push_back(held.hold(maybe_eid.as_id()));
    }
    held.release();

    return make_tuple_init(solver, eid_vec, Span{context, fid, expr}, all_compt);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> make_tuple_init(Solver& solver,
                                            const llvm::SmallVectorImpl<ExecId>& eid_vec, Span span,
                                            bool all_compt) {
    Context& context = solver.get_context();
    llvm::SmallVector<TypeId> tid_vec{};

    for (const auto eid : eid_vec) {
        const auto maybe_tid = context.infer_type_from_exec(eid);
        if (maybe_tid.empty()) {
            return {};
        }
        tid_vec.push_back(maybe_tid.as_id());
    }

    const auto maybe_anon_tid
        = TypeResolver{context, solver.get_def_visitor()}.make_anon_struct_type(tid_vec);

    if (maybe_anon_tid.empty()) {
        return {};
    }

    const auto& ty = context.type(maybe_anon_tid.as_id());

    assert(ty.holds<TypeStruct>());

    static constexpr bool should_be_compt = std::same_as<Solver, ComptExprSolver>;

    return context.emplace_exec(ExecStructInit{.member_inits = context.freeze_id_vec(eid_vec),
                                               .struct_def_id = ty.as<TypeStruct>().def_id,
                                               .anonymous = true},
                                span, should_be_compt || all_compt);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_static_assert_impl(Solver& solver, FileId fid, ScopeId scope,
                                                     const ast_expr_t* sass_expr,
                                                     OptId<DiagnosticId>* nested_out = nullptr);

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_diag_expr_impl(Solver& solver, FileId fid, ScopeId scope,
                                                 const ast_expr_t* expr,
                                                 OptId<DiagnosticId>* nested_out = nullptr);

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_diag_condition(Solver& solver, FileId fid, ScopeId scope,
                                                 const ast_expr_t* expr,
                                                 OptId<DiagnosticId>& inner_diag) {
    const ast_expr_t* unwrapped = expr;
    while (unwrapped->type == AST_EXPR_GROUPING) {
        unwrapped = unwrapped->expr.grouping.expr;
    }
    if (unwrapped->type == AST_EXPR_DIAGNOSTIC) {
        return solve_diag_expr_impl(solver, fid, scope, unwrapped, &inner_diag);
    }
    if (unwrapped->type == AST_EXPR_STATIC_ASSERT || unwrapped->type == AST_EXPR_ASSERT) {
        return solve_static_assert_impl(solver, fid, scope, unwrapped, &inner_diag);
    }
    return ComptExprSolver{solver.get_def_visitor()}.solve_expr(
        fid, scope, expr, solver.get_context().type_for_builtin(builtin_type::boolean));
}

inline void finish_diag_intrinsic(Context& context, OptId<DiagnosticId> emitted,
                                  OptId<DiagnosticId> inner_diag, OptId<DiagnosticId>* nested_out) {
    if (emitted.has_value() && inner_diag.has_value()
        && context.diagnostic(emitted.as_id()).prev.empty()) {
        context.suppress_instantiation_notes(inner_diag.as_id());
    }
    if (nested_out) {
        *nested_out = emitted.has_value() ? emitted : inner_diag;
    }
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_static_assert_impl(Solver& solver, FileId fid, ScopeId scope,
                                                     const ast_expr_t* sass_expr,
                                                     OptId<DiagnosticId>* nested_out) {
    assert(sass_expr->type == AST_EXPR_STATIC_ASSERT || sass_expr->type == AST_EXPR_ASSERT);
    Context& context = solver.get_context();
    ComptExprSolver compt{solver.get_def_visitor()};

    OptId<DiagnosticId> inner_diag{};
    auto maybe_eid = solve_diag_condition(solver, fid, scope,
                                          sass_expr->expr.static_assert_expr.inner, inner_diag);

    if (maybe_eid.empty()) {
        return std::nullopt;
    }

    const Exec& inner_exec = context.exec(maybe_eid.as_id());

    if (!inner_exec.holds<ExecConst>() || !inner_exec.as<ExecConst>().holds<bool>()) {
        return std::nullopt; // poisoned
    }

    const auto bool_val = inner_exec.as<ExecConst>().as<bool>();
    const Span inner_span = inner_exec.span;

    OptId<DiagnosticId> emitted{};
    if (!bool_val) {

        OptId<SymbolId> maybe_sid{};
        if (sass_expr->expr.static_assert_expr.maybe_string) {
            OptId<ExecId> maybe_string_eid = compt.solve_builtin_compt_expr(
                fid, scope, sass_expr->expr.static_assert_expr.maybe_string, builtin_type::str);
            if (maybe_string_eid.has_value()) {
                maybe_sid = context.exec(maybe_string_eid.as_id())
                                .template as<ExecConst>()
                                .template as<SymbolId>();
            }
        }
        const DiagnosticId d
            = maybe_sid.has_value()
                  ? context.emplace_diagnostic_with_message_value(
                        inner_span, diag_code::static_assertion_failed_colon, diag_type::error,
                        DiagnosticSymbolAfterMessage{.sid = maybe_sid.as_id()})
                  : context.emplace_diagnostic(
                        inner_span, diag_code::static_assertion_failed, diag_type::error,
                        DiagnosticSubCode{.sub_code = diag_code::condition_is_false});
        emitted = d;
    }
    finish_diag_intrinsic(context, emitted, inner_diag, nested_out);

    return context.emplace_exec(ExecConst{bool_val}, Span{context, fid, sass_expr}, true);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_diag_expr_impl(Solver& solver, FileId fid, ScopeId scope,
                                                 const ast_expr_t* expr,
                                                 OptId<DiagnosticId>* nested_out) {
    assert(expr->type == AST_EXPR_DIAGNOSTIC);
    Context& context = solver.get_context();
    ComptExprSolver compt{solver.get_def_visitor()};

    OptId<ExecId> maybe_string_eid{};
    if (expr->expr.diagnostic.maybe_second_expr) {
        maybe_string_eid = compt.solve_builtin_compt_expr(
            fid, scope, expr->expr.diagnostic.maybe_second_expr, builtin_type::str);
    } else {
        maybe_string_eid = compt.solve_builtin_compt_expr(
            fid, scope, expr->expr.diagnostic.first_expr, builtin_type::str);
    }

    if (maybe_string_eid.empty()) {
        return {};
    }

    const auto str_exec = context.exec(maybe_string_eid.as_id());

    if (!str_exec.template holds<ExecConst>()
        || !str_exec.template as<ExecConst>().template holds<SymbolId>()) {
        return {}; // poisoned
    }

    SymbolId sid = str_exec.template as<ExecConst>().template as<SymbolId>();

    auto bool_val = false;

    OptId<ExecId> maybe_bool_eid{};
    OptId<DiagnosticId> inner_diag{};
    const auto prior_diag_cnt = context.diagnostic_count();
    if (expr->expr.diagnostic.maybe_second_expr) {
        maybe_bool_eid = solve_diag_condition(solver, fid, scope, expr->expr.diagnostic.first_expr,
                                              inner_diag);
        if (maybe_bool_eid.empty()) {
            return std::nullopt;
        }

        const Exec& inner_exec = context.exec(maybe_bool_eid.as_id());

        if (!inner_exec.holds<ExecConst>()
            || !inner_exec.template as<ExecConst>().template holds<bool>()) {
            return {}; // poisoned
        }

        bool_val = inner_exec.as<ExecConst>().as<bool>();
    } else {
        bool_val = true;
    }
    const auto post_diag_cnt = context.diagnostic_count();

    diag_type t = diag_type::error;
    switch (expr->expr.diagnostic.diag_type) {
    case DIAG_TYPE_ERROR:
        t = diag_type::error;
        break;
    case DIAG_TYPE_NOTE:
        t = diag_type::note;
        break;
    case DIAG_TYPE_WARNING:
        t = diag_type::warning;
        break;
    case DIAG_TYPE_HELP:
        t = diag_type::help;
        break;
    }

    OptId<DiagnosticId> emitted{};
    if (bool_val) {
        const auto d = context.emplace_diagnostic(
            Span{context, fid, expr}, diag_code::only_message_value_is_meaningful, t,
            DiagnosticCustomComptDiag{.sid = sid}, DiagnosticInfoNoPreview{});
        if (post_diag_cnt > prior_diag_cnt) {
            context.force_link_diagnostic(d);
        }
        emitted = d;
    }
    finish_diag_intrinsic(context, emitted, inner_diag, nested_out);

    return context.emplace_compt_exec(ExecConst{bool_val}, Span{context, fid, expr});
}
struct FuncLookUp {
    OptId<DefId> func_did{};
    OptId<ExecId> maybe_solved_res{};
    OptId<ExecId> maybe_indirect_callee{};
    bool needs_generic_deduction{false};
    bool solved_in_look_up{false};
    OptId<GenericArgIdSliceId> partial_gen_args{};
};

[[nodiscard]] inline ExecId auto_deref_ref(Context& context, ExecId eid, Span span) {
    const auto maybe_tid = context.infer_type_from_exec(eid);
    if (maybe_tid.empty() || !context.type(maybe_tid.as_id()).holds<TypeRef>()) {
        return eid;
    }
    return context.emplace_exec(
        ExecDeref{.dereferenced = eid, .mut = context.ref_is_mut(context.type(maybe_tid.as_id()))},
        span);
}

[[nodiscard]] inline ExecId auto_deref_member_access(Context& context, ExecId owner, DefId member,
                                                     Span span) {
    const ExecId access_eid
        = context.emplace_exec(ExecMemberAccess{.owner = owner, .member = member}, span);
    const Type& member_ty = context.type(context.def(member).as<DefVariable>().type_id);
    if (!member_ty.holds<TypeRef>()) {
        return access_eid;
    }
    return context.emplace_exec(
        ExecDeref{.dereferenced = access_eid, .mut = context.ref_is_mut(member_ty)}, span);
}

[[nodiscard]] inline OptId<ExecId> try_checked_borrow(Context& context, ExecId inner_eid,
                                                      bool mut_borrow, Span span) {
    const Exec& inner = context.exec(inner_eid);
    if (!context.is_lvalue(inner_eid) && !inner.compt) {
        context.emplace_diagnostic(inner.span, diag_code::cannot_borrow_temporary_value,
                                   diag_type::error);
        return {};
    }

    const auto maybe_inner_tid = context.infer_type_from_exec(inner_eid);
    if (maybe_inner_tid.empty()) {
        return {};
    }

    const Type& inner_ty = context.type(maybe_inner_tid.as_id());
    const bool inner_mut = inner_ty.holds<TypeRef>() ? context.ref_is_mut(inner_ty)
                                                     : static_cast<bool>(inner_ty.mut);
    if (mut_borrow && !inner_mut) {
        DiagLinker dlinker{context};
        dlinker.link(context.emplace_diagnostic_with_message_value(
            context.exec(inner_eid).span,
            diag_code::cannot_take_a_mutable_reference_to_immutable_value_of_type, diag_type::error,
            DiagnosticTypeAfterMessage{.tid = maybe_inner_tid.as_id()}));
        if (const auto maybe_did = context.try_def_for_exec(inner_eid); maybe_did.has_value()) {
            const Def& def = context.def(maybe_did.as_id());
            dlinker.link(context.emplace_diagnostic_with_message_value(
                def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def.name}));
        }
    }

    return context.emplace_exec(ExecBorrow{.borrowee = inner_eid, .mut = mut_borrow}, span);
}

[[nodiscard]] inline OptId<DefId> struct_did_for_self_val(Context& context, ExecId self_eid) {
    const Exec& exec = context.exec(self_eid);
    if (exec.holds<ExecStructInit>()) {
        return exec.as<ExecStructInit>().struct_def_id;
    }
    const auto maybe_tid = context.infer_type_from_exec(self_eid);
    if (maybe_tid.has_value() && context.type(maybe_tid.as_id()).holds<TypeVariant>()) {
        return context.type(maybe_tid.as_id()).as<TypeVariant>().def_id;
    }
    if (maybe_tid.has_value() && context.type(maybe_tid.as_id()).holds<TypeStruct>()) {
        return context.type(maybe_tid.as_id()).as<TypeStruct>().def_id;
    }
    return {};
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> presolve_for_deduction(Solver& solver, FileId fid, ScopeId scope,
                                                   OptId<MoveMapId> maybe_move_map,
                                                   const ast_expr_t* arg) {
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        return solve_expr_helper(solver, fid, scope, maybe_move_map, arg);
    } else {
        return solver.solve_place(fid, LexicalCtx{.scope = scope, .map = maybe_move_map.as_id()},
                                  arg);
    }
}

[[nodiscard]] inline ast_expr_t make_presolved_arg(ast_expr_t* origin, ExecId eid) {
    ast_expr_t elem{};
    elem.type = AST_EXPR_PACK_ELEM;
    elem.expr.pack_elem = ast_expr_pack_elem_t{.origin = origin, .presolved = eid.raw()};
    elem.first = origin->first;
    elem.last = origin->last;
    return elem;
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> finish_presolved(Solver& solver, FileId fid, ScopeId scope,
                                             OptId<MoveMapId> maybe_move_map, ast_expr_t* origin,
                                             ExecId presolved, OptId<TypeId> maybe_into_tid) {
    const ast_expr_t elem = make_presolved_arg(origin, presolved);
    return solve_expr_helper(solver, fid, scope, maybe_move_map, &elem, maybe_into_tid);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_variant_init_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                        const ast_expr_t* fn_call_expr, DefId variant_field_did,
                        llvm::ArrayRef<OptId<ExecId>> presolved_args = {}) {
    assert(fn_call_expr->type == AST_EXPR_FN_CALL);

    static constexpr bool is_compt_eval = std::same_as<Solver, ComptExprSolver>;
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();

    const ast_expr_t* called_expr = fn_call_expr->expr.fn_call.left_expr;
    const Def& def = context.def(def_visitor.visit_as_dependent(variant_field_did));
    if (!def.holds<DefVariantField>()) {
        context.emplace_diagnostic(Span{context, fid, called_expr},
                                   diag_code::value_is_not_callable, diag_type::error,
                                   DiagnosticSubCode{.sub_code = diag_code::not_a_function});
        return {};
    }
    const DefVariantField var_field_def = def.as<DefVariantField>();
    const ast_slice_of_exprs_t args = fn_call_expr->expr.fn_call.args;
    if (args.len != var_field_def.members.len()) {
        const auto d0 = context.emplace_diagnostic_with_message_value(
            Span{context, fid, fn_call_expr}, diag_code::only_message_value_is_meaningful,
            diag_type::error,
            DiagnosticVariantInitExpectedButGotNumArgs{
                .variant_field_name = def.name,
                .expected_sid = context.symbol_id(std::to_string(var_field_def.members.len())),
                .got_sid = context.symbol_id(std::to_string(args.len))});
        const auto d1 = context.emplace_diagnostic_with_message_value(
            context.def(variant_field_did).span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = context.def(variant_field_did).name});
        context.link_diagnostic(d0, d1);
        return {};
    }
    bool cooked = false;
    bool all_compt = true;
    llvm::SmallVector<ExecId> member_init_vec;
    HeldOperands held{solver};
    for (size_t i = 0; i < args.len; i++) {
        const ast_expr_t* arg = args.start[i];
        const TypeId tid = context.def(var_field_def.members.get(i)).as<DefVariable>().type_id;
        const OptId<ExecId> maybe_eid
            = (i < presolved_args.size() && presolved_args[i].has_value())
                  ? finish_presolved(solver, fid, scope, maybe_move_map, args.start[i],
                                     presolved_args[i].as_id(), tid)
                  : solve_expr_helper(solver, fid, scope, maybe_move_map, arg, tid);
        if (maybe_eid.empty()) {
            cooked = true;
            continue; // poisoned
        }
        all_compt &= context.exec(maybe_eid.as_id()).compt;
        member_init_vec.push_back(held.hold(maybe_eid.as_id(), arg));
    }
    held.release();
    if (cooked) {
        const Def& field_def = context.def(variant_field_did);
        context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
            field_def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = field_def.name}));
        return {};
    }
    const bool should_be_compt = is_compt_eval || all_compt;
    const auto member_inits = context.freeze_id_vec(member_init_vec);
    const Span span{context, fid, fn_call_expr};
    const ExecId field_init
        = context.emplace_exec(ExecVariantFieldInit{.member_inits = member_inits,
                                                    .variant_field_def_id = variant_field_did},
                               span, should_be_compt);

    const DefId variant_did
        = def_visitor.visit_as_independent(context.def(variant_field_did).parent.as_id());
    return context.emplace_exec(
        ExecVariantInit{.payload_init = field_init,
                        .variant_def_id = variant_did,
                        .active_member_idx = context.def(variant_field_did).member_idx},
        span, should_be_compt);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<GenericArgIdSliceId>
try_gen_args_from_presolved_args(Solver& solver, FileId fid, ScopeId scope,
                                 OptId<MoveMapId> maybe_move_map, ast_slice_of_exprs_t args,
                                 DeductionGuideId guide_id, DefId generic_did,
                                 IdSlice<GenericArgId> explicit_args, ast_slice_of_params_t params,
                                 llvm::SmallVectorImpl<OptId<ExecId>>& presolved, bool& poisoned) {
    Context& context = solver.get_context();
    llvm::SmallVector<OptId<TypeId>> tids_by_arg(args.len);
    HeldOperands held{solver};
    for (const auto [i, maybe_step] :
         llvm::enumerate(deduction_steps_by_arg(context, guide_id, args.len))) {
        if (presolved[i].empty()) {
            if (maybe_step.has_value()) {
                presolved[i]
                    = presolve_for_deduction(solver, fid, scope, maybe_move_map, args.start[i]);
            } else {
                const auto maybe_tid = try_param_type_mid_deduction(
                    context, solver.get_def_visitor(), generic_did, guide_id, explicit_args,
                    params.start[i]->type, tids_by_arg);
                if (maybe_tid.has_value()) {
                    presolved[i] = solve_expr_helper(solver, fid, scope, maybe_move_map,
                                                     args.start[i], maybe_tid.as_id());
                } else if (!maybe_tid.is_tomb()) {
                    held.skip(args.start[i], maybe_move_map);
                    continue;
                }
            }
            if (presolved[i].empty()) {
                poisoned = true;
                return {};
            }
            presolved[i] = held.hold(presolved[i].as_id(), args.start[i]);
        }
        tids_by_arg[i] = solver.infer_type_from_exec(presolved[i].as_id());
    }
    held.release();
    return try_generic_args_from_deduction_guide(context, solver.get_def_visitor(), guide_id,
                                                 tids_by_arg);
}

[[nodiscard]] inline FuncLookUp known_func_look_up(Context& context, DefVisitor& def_visitor,
                                                   DefId func_did) {
    return FuncLookUp{
        .func_did = func_did,
        .needs_generic_deduction
        = context.def(def_visitor.visit_as_dependent(func_did)).holds<DefGenericFunction>()};
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_generic_variant_field_init(
    Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
    const ast_expr_t* fn_call_expr, DefId variant_did, const ast_stmt_t* field,
    OptId<TypeId> maybe_into_tid, OptId<GenericArgIdSliceId> maybe_explicit_gen_args = {}) {
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();

    const SymbolId variant_name = context.def(variant_did).name;
    const IdSlice<GenericParamId> gen_params
        = context.def(variant_did).as<DefGenericVariant>().generic_params;
    const SymbolId field_sid = context.symbol_id(field->stmt.variant_field_decl.name);

    const ast_slice_of_exprs_t args = fn_call_expr->expr.fn_call.args;
    llvm::SmallVector<OptId<ExecId>> presolved(args.len);
    OptId<GenericArgIdSliceId> maybe_gen_args = maybe_explicit_gen_args;
    OptId<DefId> maybe_instance
        = maybe_gen_args.empty() ? try_instance_from_into_type(context, variant_did, maybe_into_tid)
                                 : OptId<DefId>{};

    const auto maybe_guide = (maybe_instance.empty() && maybe_gen_args.empty())
                                 ? context.try_deduction_guide_for_params(
                                       field->stmt.variant_field_decl.params, gen_params)
                                 : OptId<DeductionGuideId>{};
    if (maybe_guide.has_value()) {
        bool poisoned = false;
        maybe_gen_args = try_gen_args_from_presolved_args(
            solver, fid, scope, maybe_move_map, args, maybe_guide.as_id(), variant_did, {},
            field->stmt.variant_field_decl.params, presolved, poisoned);
        if (poisoned) {
            return {};
        }
    }

    if (maybe_instance.empty() && maybe_gen_args.empty()) {
        const auto d0 = context.emplace_diagnostic_with_message_value(
            Span{context, fid, fn_call_expr},
            diag_code::cannot_deduce_generic_parameters_for_variant, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = variant_name});
        const auto d1 = context.emplace_diagnostic_with_message_value(
            context.name_span_for_def(variant_did), diag_code::declared_here_as_generic,
            diag_type::note, DiagnosticSymbolBeforeMessage{.sid = variant_name});
        context.link_diagnostic(d0, d1);
        return {};
    }

    if (maybe_instance.empty()) {
        maybe_instance = context.try_generic_instantiation(
            def_visitor, variant_did, maybe_gen_args.as_id(), Span{context, fid, fn_call_expr});
    }
    if (maybe_instance.empty()) {
        return {};
    }
    const DefId instance_did = def_visitor.visit_as_dependent(maybe_instance.as_id());
    const OptId<DefId> maybe_field_did
        = context.look_up_local_type(context.scope_for_def(instance_did), field_sid);
    if (maybe_field_did.empty()) {
        return {};
    }
    return solve_variant_init_impl(solver, fid, scope, maybe_move_map, fn_call_expr,
                                   maybe_field_did.as_id(), presolved);
}

template <IsExprSolver Solver>
[[nodiscard]] std::optional<OptId<ExecId>>
try_deduced_variant_init(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                         const ast_expr_t* fn_call_expr, DefId variant_did, SymbolId field_sid,
                         OptId<TypeId> maybe_into_tid = {}) {
    Context& context = solver.get_context();

    if (!context.def(variant_did).holds<DefGenericVariant>()) {
        return std::nullopt;
    }
    const ast_stmt_t* field = context.find_generic_variant_field_decl(variant_did, field_sid);
    if (!field) {
        return std::nullopt;
    }
    return solve_generic_variant_field_init(solver, fid, scope, maybe_move_map, fn_call_expr,
                                            variant_did, field, maybe_into_tid);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_fn_call_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                   const ast_expr_t* expr, OptId<ExecId> maybe_self_val = std::nullopt,
                   OptId<TypeId> maybe_into_tid = {}, OptId<DefId> maybe_known_func_did = {},
                   OptId<SymbolId> maybe_callable_sid = {});

template <IsExprSolver Solver>
[[nodiscard]] std::optional<OptId<ExecId>>
try_deduced_static_fn_call(Solver& solver, FileId fid, ScopeId scope,
                           OptId<MoveMapId> maybe_move_map, const ast_expr_t* fn_call_expr,
                           DefId struct_did, SymbolId fn_sid, Span called_span,
                           OptId<TypeId> maybe_into_tid, IdSlice<GenericArgId> explicit_args = {}) {
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();

    if (!context.def(struct_did).holds<DefGenericStruct>()) {
        return std::nullopt;
    }
    const ast_stmt_fn_decl_t* fn_decl
        = context.find_generic_struct_static_fn_decl(struct_did, fn_sid);
    if (!fn_decl) {
        return std::nullopt;
    }

    const ast_slice_of_exprs_t args = fn_call_expr->expr.fn_call.args;
    llvm::SmallVector<OptId<ExecId>, 8> presolved(args.len);
    OptId<GenericArgIdSliceId> maybe_gen_args{};
    // a `Self` return takes its generic args from the expected type first
    const ast_type_t* ret = fn_decl->return_type;
    if (explicit_args.is_empty() && ret && ret->tag == AST_TYPE_BASE && ret->type.base.id.len == 1
        && context.symbol_id(ret->type.base.id.start[0]) == context.template symbol_id<"Self">()) {
        if (const auto maybe_into
            = try_instance_from_into_type(context, struct_did, maybe_into_tid)) {
            maybe_gen_args = context.search_for_gen_args_for_def(maybe_into.as_id());
        }
    }
    const GuideSurroundings surroundings{.generic_struct = struct_did,
                                         .bounds = fn_decl->generic_params};
    const IdSlice<GenericParamId> params
        = context.def(struct_did).as<DefGenericStruct>().generic_params;
    // too few explicit args only leave the rest to deduce for a non-generic fn
    if (!explicit_args.is_empty() && (fn_decl->is_generic || explicit_args.len() >= params.len())) {
        return std::nullopt;
    }
    // past the explicit args, deduce as many as possible, so deduction beats defaults
    const HirSize first = explicit_args.len();
    const HirSize required = std::max(first, context.num_required_gen_params(params));
    for (HirSize end = params.len(); maybe_gen_args.empty() && end > first && end >= required;
         --end) {
        const auto maybe_guide = context.try_deduction_guide_for_params(
            fn_decl->params, params.sub_slice(first, end), true, &surroundings);
        if (maybe_guide.empty()) {
            continue;
        }
        bool poisoned = false;
        maybe_gen_args = try_gen_args_from_presolved_args(
            solver, fid, scope, maybe_move_map, args, maybe_guide.as_id(), struct_did,
            explicit_args, fn_decl->params, presolved, poisoned);
        if (poisoned) {
            return OptId<ExecId>{};
        }
    }
    if (!explicit_args.is_empty()) {
        maybe_gen_args = with_explicit_gen_args(
            context, explicit_args,
            maybe_gen_args ? context.gen_arg_id_slice(maybe_gen_args.as_id())
                           : IdSlice<GenericArgId>{});
    }
    // instantiation defaults the rest, so this is only for when nothing was deduced
    if (maybe_gen_args.empty()) {
        maybe_gen_args = context.try_with_default_gen_args(def_visitor, struct_did, {},
                                                           Span{context, fid, fn_call_expr});
    }
    if (maybe_gen_args.empty()) {
        const SymbolId struct_name = context.def(struct_did).name;
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            Span{context, fid, fn_call_expr},
            diag_code::cannot_deduce_generic_parameters_for_struct, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_name}));
        dl.link(context.emplace_diagnostic_with_message_value(
            context.name_span_for_def(struct_did), diag_code::declared_here_as_generic,
            diag_type::note, DiagnosticSymbolBeforeMessage{.sid = struct_name}));
        return OptId<ExecId>{};
    }

    const auto maybe_instance = context.try_generic_instantiation(
        def_visitor, struct_did, maybe_gen_args.as_id(), Span{context, fid, fn_call_expr});
    if (maybe_instance.empty()) {
        return OptId<ExecId>{};
    }
    const auto maybe_func_did = context.look_up_member_function_guarding_hid(
        def_visitor, def_visitor.visit_as_dependent(maybe_instance.as_id()), fn_sid, called_span,
        scope);
    if (maybe_func_did.empty()) {
        return OptId<ExecId>{};
    }

    llvm::SmallVector<ast_expr_t, 8> elems{};
    llvm::SmallVector<ast_expr_t*, 8> call_args{};
    elems.reserve(args.len);
    for (size_t i = 0; i < args.len; ++i) {
        if (presolved[i].empty()) {
            call_args.push_back(args.start[i]);
            continue;
        }
        call_args.push_back(
            &elems.emplace_back(make_presolved_arg(args.start[i], presolved[i].as_id())));
    }
    ast_expr_t call = *fn_call_expr;
    call.expr.fn_call.args
        = ast_slice_of_exprs_t{.start = call_args.data(), .len = call_args.size()};
    return solve_fn_call_impl(
        solver, fid, scope, maybe_move_map, &call, std::nullopt, maybe_into_tid,
        context.try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_func_did.as_id())));
}

/// tries to look up a function from an expression, and optionally a "self" value, if it exists
///
/// self values are just the the left side of this: self.do_something()
template <IsExprSolver Solver>
[[nodiscard]] std::optional<FuncLookUp>
try_indirect_fn_look_up(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                        const ast_expr_t* expr, OptId<ExecId> maybe_callee_eid = std::nullopt) {
    Context& context = solver.get_context();
    const ast_expr_t* called = expr->expr.fn_call.left_expr;
    if (maybe_callee_eid.empty()) {
        maybe_callee_eid = solve_expr_helper(solver, fid, scope, maybe_move_map, called);
        if (maybe_callee_eid.empty()) {
            return {}; // poisoned
        }
    }
    const auto maybe_tid = context.infer_type_from_exec(maybe_callee_eid.as_id());
    if (maybe_tid.empty()) {
        return {}; // poisoned
    }
    if (!context.type(maybe_tid.as_id()).holds<TypeFnPtr>()) {
        // `callee(args)` is `callee.invoke(args)`
        if (const auto maybe_invoke
            = context.try_invoke_method(solver.get_def_visitor(), maybe_tid.as_id())) {
            return FuncLookUp{.maybe_solved_res = solve_fn_call_impl(
                                  solver, fid, scope, maybe_move_map, expr, maybe_callee_eid, {},
                                  maybe_invoke, context.symbol_id(Span{context, fid, called})),
                              .solved_in_look_up = true};
        }
        context.emplace_diagnostic(Span{context, fid, called}, diag_code::value_is_not_callable,
                                   diag_type::error,
                                   DiagnosticSubCode{.sub_code = diag_code::not_a_function});
        return {};
    }
    return FuncLookUp{.maybe_indirect_callee = maybe_callee_eid};
}

template <IsExprSolver Solver>
[[nodiscard]] std::optional<FuncLookUp>
try_fn_look_up_from_expr_impl(Solver& solver, FileId fid, ScopeId scope,
                              OptId<MoveMapId> maybe_move_map, const ast_expr_t* expr,
                              OptId<ExecId> maybe_self_val, OptId<TypeId> maybe_into_tid = {}) {
    static constexpr bool is_compt_eval = std::same_as<Solver, ComptExprSolver>;
    Context& context = solver.get_context();
    DefVisitor& def_visitor = solver.get_def_visitor();

    OptId<DefId> maybe_func_did{};
    bool needs_generic_deduction{false};
    OptId<ExecId> maybe_res{};
    OptId<GenericArgIdSliceId> partial_gen_args{};

    if (maybe_self_val.has_value()) {
        const ast_expr_t* called = expr->expr.fn_call.left_expr;
        if (called->type == AST_EXPR_ID) {

            token_ptr_slice_t id_slice = called->expr.id.slice;
            if (id_slice.len > 1) {
                context.emplace_diagnostic(Span{context, fid, called},
                                           diag_code::scoped_identifer_not_allowed_here,
                                           diag_type::error);
            }
            const token_t* id_tok = id_slice.start[0];
            const SymbolId func_name = context.symbol_id(id_tok);
            const Span fn_name_span{context, fid, id_tok};
            const auto prior_diag_cnt = context.diagnostic_count();

            // structs have special look up rules cuz we need to look into their member
            // functions
            if (const auto maybe_struct_did
                = struct_did_for_self_val(context, maybe_self_val.as_id());
                maybe_struct_did.has_value()) {
                const DefId struct_did = maybe_struct_did.as_id();
                if (!context.def(struct_did).template holds_any_of<DefStruct, DefVariant>()) {
                    return std::nullopt;
                }
                if (expr->expr.fn_call.is_generic) {
                    if (const auto maybe_gen_arg_id = solver.lower_generic_args(
                            fid, scope, expr->expr.fn_call.generic_args, false);
                        maybe_gen_arg_id.has_value()) {
                        maybe_func_did = context.look_up_generic_member_function_guarding_hid(
                            def_visitor, context.def(struct_did), func_name,
                            Span{context, fid, expr->expr.fn_call.left_expr}, scope,
                            maybe_gen_arg_id.as_id(), &partial_gen_args);
                    }
                } else {
                    maybe_func_did = context.look_up_member_function_guarding_hid(
                        def_visitor, struct_did, func_name, fn_name_span, scope);
                }
            } else {
                ScopeId fn_scope = scope;
                if (const auto maybe_tid = context.infer_type_from_exec(maybe_self_val.as_id())) {
                    const auto maybe_method_scope = context.try_scope_for_type(maybe_tid.as_id());
                    if (maybe_method_scope.has_value()
                        && context.scope(maybe_method_scope.as_id())
                               .already_defines_variable(func_name)
                               .has_value()) {
                        fn_scope = maybe_method_scope.as_id();
                    }
                }
                if (expr->expr.fn_call.is_generic) {
                    if (const auto maybe_gen_arg_id = solver.lower_generic_args(
                            fid, scope, expr->expr.fn_call.generic_args, false);
                        maybe_gen_arg_id.has_value()) {
                        maybe_func_did = context.look_up_scoped_variable_generic(
                            def_visitor, fn_scope,
                            context.freeze_id_vec(llvm::SmallVector<SymbolId, 1>{func_name}),
                            Span{context, fid, expr->expr.fn_call.left_expr},
                            maybe_gen_arg_id.as_id());
                    }
                    if (maybe_func_did.has_value()) {
                        maybe_func_did = context.try_func_did(maybe_func_did.as_id());
                    }
                } else {
                    maybe_func_did = context.look_up_variable(fn_scope, func_name);
                    if (maybe_func_did.has_value()) {
                        maybe_func_did = context.try_func_did(maybe_func_did.as_id());
                    }
                }
            }

            if (maybe_func_did.empty()) {
                if (context.diagnostic_count() == prior_diag_cnt) {
                    context.report_use_of_undeclared(scope, scope_kind::variable,
                                                     context.freeze_id_vec({func_name}),
                                                     fn_name_span);
                }
                return std::nullopt;
            }
        } else {
            const auto maybe_callable_eid
                = solve_expr_helper(solver, fid, scope, maybe_move_map, called);
            if (maybe_callable_eid.empty()) {
                return {}; // posioned
            }
            const Exec& e = context.exec(maybe_callable_eid.as_id());
            if (!e.holds<ExecFnPtr>()) {
                context.emplace_diagnostic(
                    e.span, diag_code::value_is_not_callable, diag_type::error,
                    DiagnosticSubCode{.sub_code = diag_code::not_a_function});
                return {};
            }
            maybe_func_did = e.as<ExecFnPtr>().func_def_id;
        }

        maybe_func_did
            = context.try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_func_did.as_id()));
        const Def& func_def = context.def(maybe_func_did.as_id());

        if (!func_def.holds<DefFunction>()) {
            if (func_def.holds<DefGenericFunction>()) {
                needs_generic_deduction = true;
            } else if (!is_compt_eval && func_def.holds<DefVariable>() && !func_def.statik) {
                // a function pointer or callable field, called thru its runtime value
                const ExecId callee_eid
                    = auto_deref_member_access(context, maybe_self_val.as_id(),
                                               maybe_func_did.as_id(), Span{context, fid, called});
                return try_indirect_fn_look_up(solver, fid, scope, maybe_move_map, expr,
                                               callee_eid);
            } else {
                context.emplace_diagnostic(
                    Span{context, fid, called}, diag_code::value_is_not_callable, diag_type::error,
                    DiagnosticSubCode{.sub_code = diag_code::not_a_function});
                return {};
            }
        }
    } else {
        const ast_expr_t* called = expr->expr.fn_call.left_expr;
        if (called->type == AST_EXPR_ID) {
            token_ptr_slice_t id_slice = called->expr.id.slice;

            const Span called_span{context, fid, id_slice};

            const auto sid_slice = context.symbol_slice(id_slice);

            const auto prior_diag_cnt = context.diagnostic_count();

            if (expr->expr.fn_call.is_generic) {
                const auto maybe_gen_arg_id
                    = solver.lower_generic_args(fid, scope, expr->expr.fn_call.generic_args, false);
                // args falling short of a generic struct leave its static fn to deduce the rest
                if (const OptId<DefId> maybe_prefix_did
                    = maybe_gen_arg_id.has_value()
                          ? try_generic_type_prefix(context, def_visitor, scope, sid_slice,
                                                    called_span)
                          : OptId<DefId>{}) {
                    if (const auto maybe_res = try_deduced_static_fn_call(
                            solver, fid, scope, maybe_move_map, expr, maybe_prefix_did.as_id(),
                            context.symbol_id(sid_slice.last_elem()), called_span, maybe_into_tid,
                            context.gen_arg_id_slice(maybe_gen_arg_id.as_id()))) {
                        return FuncLookUp{.maybe_solved_res = maybe_res.value(),
                                          .needs_generic_deduction = false,
                                          .solved_in_look_up = true};
                    }
                }
                if (maybe_gen_arg_id.has_value()) {
                    maybe_func_did = context.look_up_scoped_variable_generic(
                        def_visitor, scope, sid_slice, called_span, maybe_gen_arg_id.as_id(),
                        &partial_gen_args);
                }
            } else {
                maybe_func_did = context.look_up_scoped_variable(scope, sid_slice, called_span);
            }

            if (maybe_func_did.empty() && !expr->expr.fn_call.is_generic) {
                if (const OptId<DefId> maybe_prefix_did = try_generic_type_prefix(
                        context, def_visitor, scope, sid_slice, called_span)) {
                    const SymbolId last_sid = context.symbol_id(sid_slice.last_elem());
                    auto maybe_res = try_deduced_variant_init(solver, fid, scope, maybe_move_map,
                                                              expr, maybe_prefix_did.as_id(),
                                                              last_sid, maybe_into_tid);
                    if (!maybe_res.has_value()) {
                        maybe_res = try_deduced_static_fn_call(
                            solver, fid, scope, maybe_move_map, expr, maybe_prefix_did.as_id(),
                            last_sid, called_span, maybe_into_tid);
                    }
                    if (maybe_res.has_value()) {
                        return FuncLookUp{.maybe_solved_res = maybe_res.value(),
                                          .needs_generic_deduction = false,
                                          .solved_in_look_up = true};
                    }
                }
                // nothing left to deduce, so use any defaults
                maybe_func_did
                    = context.look_up_scoped_variable(scope, sid_slice, called_span, &def_visitor);
            }

            if (maybe_func_did.empty()) {

                if (const auto maybe_alias_did
                    = try_generic_variant_field_alias(context, def_visitor, scope, sid_slice)) {
                    OptId<GenericArgIdSliceId> maybe_explicit_gen_args{};
                    if (expr->expr.fn_call.is_generic) {
                        maybe_explicit_gen_args = solver.lower_generic_args(
                            fid, scope, expr->expr.fn_call.generic_args, false);
                        if (maybe_explicit_gen_args.empty()) {
                            return std::nullopt;
                        }
                    }
                    const DefId alias_did = maybe_alias_did.as_id();
                    return FuncLookUp{
                        .maybe_solved_res = solve_generic_variant_field_init(
                            solver, fid, scope, maybe_move_map, expr,
                            context.def(alias_did).as<DefGenericVariantField>().generic_variant,
                            context.def_ast_node(alias_did), maybe_into_tid,
                            maybe_explicit_gen_args),
                        .needs_generic_deduction = false,
                        .solved_in_look_up = true};
                }

                // try as variant init, since they take the form of function calls but live in
                // the "type" namespace
                if (expr->expr.fn_call.is_generic) {
                    if (const auto maybe_gen_arg_id = solver.lower_generic_args(
                            fid, scope, expr->expr.fn_call.generic_args, false);
                        maybe_gen_arg_id.has_value()) {
                        maybe_func_did = context.look_up_scoped_type_generic(
                            def_visitor, scope, sid_slice, called_span, maybe_gen_arg_id.as_id());
                    }
                } else {
                    maybe_func_did
                        = context.look_up_scoped_type(scope, sid_slice, called_span, &def_visitor);
                }

                if (maybe_func_did.has_value()) {
                    maybe_res = solve_variant_init_impl(solver, fid, scope, maybe_move_map, expr,
                                                        maybe_func_did.as_id());
                    return FuncLookUp{.func_did = maybe_func_did.as_id(),
                                      .maybe_solved_res = maybe_res,
                                      .needs_generic_deduction = needs_generic_deduction,
                                      .solved_in_look_up = true};
                }

                OptId<DefId> maybe_into_variant_did{};
                if (!expr->expr.fn_call.is_generic && sid_slice.len() == 1) {
                    maybe_into_variant_did
                        = try_variant_from_into_type(context, def_visitor, maybe_into_tid);
                    if (maybe_into_variant_did.has_value()) {
                        if (const auto maybe_field_did = try_variant_field_in(
                                context, def_visitor, maybe_into_variant_did.as_id(),
                                context.symbol_id(sid_slice.begin()))) {
                            return FuncLookUp{.maybe_solved_res = solve_variant_init_impl(
                                                  solver, fid, scope, maybe_move_map, expr,
                                                  maybe_field_did.as_id()),
                                              .needs_generic_deduction = false,
                                              .solved_in_look_up = true};
                        }
                    }
                }

                if (expr->expr.fn_call.is_generic) {
                    const auto maybe_did
                        = context.look_up_scoped_variable(scope, sid_slice, called_span);
                    if (maybe_did.has_value()
                        && context.def(def_visitor.visit_as_dependent(maybe_did.as_id()))
                               .template holds<DefMalformed>()) {
                        return {}; // poisoned
                    }
                }

                // no corresponding variant either, so this is just the
                // use_of_undeclared_identifier
                if (prior_diag_cnt == context.diagnostic_count()) {
                    diag_undeclared_with_into_variant_note(context, scope, called_span, sid_slice,
                                                           maybe_into_variant_did);
                }

                return std::nullopt;
            }
        } else {
            const auto maybe_callable_eid
                = solve_expr_helper(solver, fid, scope, maybe_move_map, called);
            if (maybe_callable_eid.empty()) {
                return {}; // posioned
            }
            const Exec& e = context.exec(maybe_callable_eid.as_id());
            if (!e.holds<ExecFnPtr>()) {
                if constexpr (!is_compt_eval) {
                    return try_indirect_fn_look_up(solver, fid, scope, maybe_move_map, expr,
                                                   maybe_callable_eid);
                }
                context.emplace_diagnostic(
                    e.span, diag_code::value_is_not_callable, diag_type::error,
                    DiagnosticSubCode{.sub_code = diag_code::not_a_function});
                return {};
            }
            maybe_func_did = e.as<ExecFnPtr>().func_def_id;
        }

        maybe_func_did
            = context.try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_func_did.as_id()));

        const Def& called_def = context.def(def_visitor.visit_as_dependent(maybe_func_did.as_id()));
        if (!called_def.holds<DefFunction>()) {
            if (called_def.holds<DefMalformed>()) {
                return {}; // poisoned
            }
            if (called_def.holds<DefGenericFunction>()) {
                needs_generic_deduction = true;
            } else if (!is_compt_eval && called_def.holds<DefVariable>()) {
                return try_indirect_fn_look_up(solver, fid, scope, maybe_move_map, expr);
            } else {
                if (called->type == AST_EXPR_ID && !expr->expr.fn_call.is_generic) {
                    const token_ptr_slice_t id_slice = called->expr.id.slice;
                    const Span called_span{context, fid, id_slice};
                    const auto sid_slice = context.symbol_slice(id_slice);
                    if (const OptId<DefId> maybe_prefix_did = try_generic_type_prefix(
                            context, def_visitor, scope, sid_slice, called_span)) {
                        if (const auto maybe_called = try_deduced_static_fn_call(
                                solver, fid, scope, maybe_move_map, expr, maybe_prefix_did.as_id(),
                                context.symbol_id(sid_slice.last_elem()), called_span,
                                maybe_into_tid)) {
                            return FuncLookUp{.maybe_solved_res = maybe_called.value(),
                                              .needs_generic_deduction = false,
                                              .solved_in_look_up = true};
                        }
                    }
                }
                context.emplace_diagnostic(
                    Span{context, fid, called}, diag_code::value_is_not_callable, diag_type::error,
                    DiagnosticSubCode{.sub_code = diag_code::not_a_function});
                return {};
            }
        }
    }
    if (maybe_func_did.has_value()) {
        return FuncLookUp{.func_did = maybe_func_did.as_id(),
                          .maybe_solved_res = maybe_res,
                          .needs_generic_deduction = needs_generic_deduction,
                          .solved_in_look_up = false, // we early return in that case
                          .partial_gen_args = partial_gen_args};
    }
    return {};
}

/// mutates out_args and func_did as needed
///
/// - func_did is mutated only if we use the args to deduce generic arguments and thus update
/// the func_did from a raw DefGenericFunction to a concrete, instantiated DefFunction
///
/// returns true on success, else false
[[nodiscard]] inline bool is_c_string_type(Context& context, TypeId tid) {
    const Type& ty = context.type(tid);
    if (!ty.holds<TypePtr>()) {
        return false;
    }
    const Type& pointee = context.type(ty.as<TypePtr>().inner);
    return !pointee.mut && pointee.holds<TypeBuiltin>()
           && (pointee.as<TypeBuiltin>().type == builtin_type::u8
               || pointee.as<TypeBuiltin>().type == builtin_type::voidd);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_c_string_arg(Solver& solver, FileId fid, ScopeId scope,
                                               OptId<MoveMapId> maybe_move_map,
                                               const ast_expr_t* arg, TypeId param_tid) {
    Context& context = solver.get_context();
    const auto maybe_arg_eid = solve_expr_helper(solver, fid, scope, maybe_move_map, arg);
    if (maybe_arg_eid.empty()) {
        return {};
    }
    const ExecId arg_eid = maybe_arg_eid.as_id();
    if (const auto maybe_tid = context.infer_type_from_exec(arg_eid);
        maybe_tid.has_value() && context.type(maybe_tid.as_id()).holds<TypeBuiltin>()
        && context.type(maybe_tid.as_id()).as<TypeBuiltin>().type == builtin_type::str) {
        return context.emplace_exec(
            ExecBuiltinAccess{.from = arg_eid, .kind = builtin_access::str_ptr},
            context.exec(arg_eid).span);
    }
    return check_solved_exec_against<Solver>(context, arg_eid, param_tid);
}

[[nodiscard]] inline OptId<TypeId> c_promoted_type(Context& context, TypeId tid) {
    while (context.type(tid).holds<TypeDeftype>()) {
        tid = context.type(tid).as<TypeDeftype>().true_type;
    }
    if (!context.type(tid).holds<TypeBuiltin>()) {
        return {};
    }
    switch (context.type(tid).as<TypeBuiltin>().type) {
    case builtin_type::i8:
    case builtin_type::i16:
    case builtin_type::u8:
    case builtin_type::u16:
    case builtin_type::boolean:
        return context.type_for_builtin(builtin_type::i32);
    case builtin_type::f32:
        return context.type_for_builtin(builtin_type::f64);
    default:
        return {};
    }
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_c_variadic_arg(Solver& solver, FileId fid, ScopeId scope,
                                                 OptId<MoveMapId> maybe_move_map,
                                                 const ast_expr_t* arg) {
    Context& context = solver.get_context();
    const auto maybe_arg_eid = solve_expr_helper(solver, fid, scope, maybe_move_map, arg);
    if (maybe_arg_eid.empty()) {
        return {};
    }
    const ExecId arg_eid = maybe_arg_eid.as_id();
    const auto maybe_tid = context.infer_type_from_exec(arg_eid);
    if (maybe_tid.empty()) {
        return {};
    }
    const Span span = context.exec(arg_eid).span;
    if (const Type& ty = context.type(maybe_tid.as_id());
        ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::str) {
        return context.emplace_exec(
            ExecBuiltinAccess{.from = arg_eid, .kind = builtin_access::str_ptr}, span);
    }
    if (const auto maybe_promoted = c_promoted_type(context, maybe_tid.as_id())) {
        return context.emplace_exec(ExecCast{.exec = arg_eid, .target_tid = maybe_promoted.as_id()},
                                    span);
    }
    return arg_eid;
}

template <IsExprSolver Solver>
[[nodiscard]] bool try_fn_args_from_expr_and_preliminary_function_def_id_impl(
    Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
    const ast_expr_t* expr, OptId<ExecId> maybe_self_val, DefId& func_did,
    const bool needs_generic_deduction, llvm::SmallVectorImpl<ExecId>& out_args,
    OptId<TypeId> maybe_into_tid = {}, OptId<GenericArgIdSliceId> maybe_partial_gen_args = {},
    OptId<SymbolId> maybe_callable_sid = {}) {
    Context& context = solver.get_context();
    // a sugared `invoke` call goes by its callee's name
    const SymbolId fn_sid
        = maybe_callable_sid.has_value() ? maybe_callable_sid.as_id() : context.def(func_did).name;

    HeldOperands held_self{solver};
    if (maybe_self_val.has_value()) {
        maybe_self_val = held_self.hold(maybe_self_val.as_id());
        out_args.push_back(maybe_self_val.as_id());
    }

    const auto prior_diag_cnt = context.diagnostic_count();
    // not known for a generic function until it's instantiated
    const auto is_poisoned = [&context, &func_did] {
        const Def& func = context.def(func_did);
        return func.holds<DefFunction>() && func.as<DefFunction>().poisoned();
    };

    HirSize total_arg_cnt = 0;
    bool issue = false;
    ast_slice_of_exprs_t exprs = expr->expr.fn_call.args;
    ast_expr_t pack_tuple{};
    llvm::SmallVector<ast_expr_t*, 8> packed_exprs{};
    if (const auto maybe_pack = context.pack_param_index(func_did);
        maybe_pack.has_value() && exprs.len >= maybe_pack.value()) {
        const HirSize k = maybe_pack.value();
        const bool has_trailing = exprs.len > k;
        pack_tuple.type = AST_EXPR_TUPLE_INIT;
        pack_tuple.expr.tuple.exprs = {.start = exprs.start + k, .len = exprs.len - k};
        pack_tuple.first = has_trailing ? exprs.start[k]->first : expr->last;
        pack_tuple.last = has_trailing ? exprs.start[exprs.len - 1]->last : expr->last;
        packed_exprs.append(exprs.start, exprs.start + k);
        packed_exprs.push_back(&pack_tuple);
        exprs = {.start = packed_exprs.data(), .len = packed_exprs.size()};
    }
    const auto solve_arg
        = [&](const ast_expr_t* arg, OptId<TypeId> maybe_arg_into_tid) -> OptId<ExecId> {
        if (arg != &pack_tuple) {
            return solve_expr_helper(solver, fid, scope, maybe_move_map, arg, maybe_arg_into_tid);
        }
        const ast_slice_of_exprs_t elems = pack_tuple.expr.tuple.exprs;
        IdSlice<DefId> members{};
        if (maybe_arg_into_tid.has_value()) {
            const Type& into_ty = context.type(maybe_arg_into_tid.as_id());
            if (into_ty.holds<TypeStruct>() && into_ty.as<TypeStruct>().anonymous) {
                members
                    = context.def(into_ty.as<TypeStruct>().def_id).as<DefStruct>().ordered_members;
            }
        }
        const auto member_tid = [&](HirSize i) -> OptId<TypeId> {
            if (members.len() != elems.len) {
                return {};
            }
            return context.def(members.get(i)).as<DefVariable>().type_id;
        };
        llvm::SmallVector<ExecId> eid_vec{};
        bool all_compt = true;
        HeldOperands held{solver};
        for (HirSize i = 0; i < elems.len; i++) {
            const auto maybe_eid
                = solve_expr_helper(solver, fid, scope, maybe_move_map, elems.start[i],
                                    elems.len == 1 ? OptId<TypeId>{} : member_tid(i));
            if (maybe_eid.empty()) {
                return {};
            }
            all_compt &= context.exec(maybe_eid.as_id()).compt;
            eid_vec.push_back(held.hold(maybe_eid.as_id()));
        }
        held.release();
        if (elems.len == 1) {
            if (const auto maybe_member_tid = member_tid(0)) {
                const auto maybe_checked = check_solved_exec_against<Solver>(
                    context, eid_vec[0], maybe_member_tid.as_id());
                if (maybe_checked.empty()) {
                    return {};
                }
                eid_vec[0] = maybe_checked.as_id();
            }
        }
        const auto maybe_tuple
            = make_tuple_init(solver, eid_vec, Span{context, fid, arg}, all_compt);
        if (maybe_tuple.empty() || !maybe_arg_into_tid.has_value() || is_poisoned()) {
            return maybe_tuple;
        }
        return check_solved_exec_against<Solver>(context, maybe_tuple.as_id(),
                                                 maybe_arg_into_tid.as_id());
    };
    IdSlice<DefId> params{};

    const auto check_too_many_args =
        [&context, fn_sid, maybe_callable_sid](HirSize arg_cnt, HirSize param_cnt,
                                               OptId<ExecId> maybe_self_val, FileId fid,
                                               const ast_expr_t* expr, ast_slice_of_exprs_t exprs) {
            auto adjusted_param_len = param_cnt - (maybe_self_val.has_value() ? 1 : 0);

            if (arg_cnt != adjusted_param_len) {

                if (param_cnt != 0) {
                    auto params_len_sym_id = ExecConst{adjusted_param_len}.to_symbol_id(context);
                    auto args_len_sym_id = ExecConst{arg_cnt}.to_symbol_id(context);

                    Span span_of_interest
                        = ((arg_cnt < adjusted_param_len) || exprs.len == 0)
                              ? Span{context, fid, expr->last}
                              : Span::combine(Span{context, fid, exprs.start[0]->first},
                                              Span{context, fid, exprs.start[exprs.len - 1]->last});

                    context.emplace_diagnostic_with_message_value(
                        span_of_interest, diag_code::expected, diag_type::error,
                        DiagnosticSymButGotSym{.leading = fn_sid,
                                               .sid1 = params_len_sym_id,
                                               .sid2 = args_len_sym_id,
                                               .callable = maybe_callable_sid.has_value()});
                } else if (maybe_self_val.has_value()) {
                    context.emplace_diagnostic(
                        Span{context, fid, expr},
                        diag_code::free_function_taking_zero_arguments_called_as_method,
                        diag_type::error);
                } else {
                    context.emplace_diagnostic_with_message_value(
                        Span{context, fid, expr}, diag_code::takes_no_arguments, diag_type::error,
                        DiagnosticSymbolBeforeMessage{.sid = fn_sid});
                }
                return true;
            }
            return false;
        };

    if (needs_generic_deduction) {
        const HirSize self_offset = maybe_self_val.has_value() ? 1 : 0;
        const HirSize total_args = self_offset + exprs.len;
        const ast_stmt_t* gen_fn_node = context.def_ast_node(func_did);
        const bool is_fn_decl = gen_fn_node && gen_fn_node->type == AST_STMT_FN_DECL;
        const IdSlice<GenericArgId> explicit_args
            = maybe_partial_gen_args.has_value()
                  ? context.gen_arg_id_slice(maybe_partial_gen_args.as_id())
                  : IdSlice<GenericArgId>{};
        IdSlice<GenericParamId> all_params{};
        IdSlice<GenericParamId> deduced_params{};
        if (context.def(func_did).holds<DefGenericFunction>()) {
            all_params = context.def(func_did).as<DefGenericFunction>().generic_params;
            deduced_params = IdSlice<GenericParamId>{all_params.get(explicit_args.len()),
                                                     all_params.len() - explicit_args.len()};
        }
        auto maybe_deduction_guide
            = explicit_args.is_empty() ? context.deduction_guide_for_def(func_did)
              : is_fn_decl ? context.try_deduction_guide_for_function(gen_fn_node->stmt.fn_decl,
                                                                      deduced_params)
                           : OptId<DeductionGuideId>{};
        const auto maybe_usable_into_tid = usable_into_tid(context, maybe_into_tid);
        // only deduce up to the defaults when all can't be, even with the expected type
        if (const HirSize required = context.num_required_gen_params(all_params);
            maybe_deduction_guide.empty() && is_fn_decl && required < all_params.len()
            && !(maybe_usable_into_tid.has_value()
                 && (context.try_deduction_guide_for_type(gen_fn_node->stmt.fn_decl->return_type,
                                                          deduced_params)
                     || context.try_deduction_guide_for_function(gen_fn_node->stmt.fn_decl,
                                                                 deduced_params, true)))) {
            deduced_params = IdSlice<GenericParamId>{
                deduced_params.begin(),
                required > explicit_args.len() ? required - explicit_args.len() : 0};
            if (!deduced_params.is_empty()) {
                maybe_deduction_guide = context.try_deduction_guide_for_function(
                    gen_fn_node->stmt.fn_decl, deduced_params);
            }
        }
        const HirSize implicit_self_offset
            = (is_fn_decl && gen_fn_node->stmt.fn_decl->kw->type == TOK_MT) ? 1 : 0;

        llvm::SmallVector<OptId<ExecId>> solved_args(total_args);
        OptId<GenericArgIdSliceId> maybe_gen_args{};

        if (maybe_usable_into_tid.has_value() && is_fn_decl && !deduced_params.is_empty()
            && context.def(func_did).holds<DefGenericFunction>()) {
            if (const auto maybe_ret_guide = context.try_deduction_guide_for_type(
                    gen_fn_node->stmt.fn_decl->return_type, deduced_params)) {
                const OptId<TypeId> into_tids[] = {maybe_usable_into_tid};
                maybe_gen_args = try_generic_args_from_deduction_guide(
                    context, solver.get_def_visitor(), maybe_ret_guide.as_id(), into_tids);
            }
            // neither the args nor the expected type give everything, so try both
            if (maybe_gen_args.empty() && maybe_deduction_guide.empty()) {
                maybe_deduction_guide = context.try_deduction_guide_for_function(
                    gen_fn_node->stmt.fn_decl, deduced_params, true);
            }
        }

        if (maybe_gen_args.empty() && maybe_deduction_guide.has_value()) {
            if (maybe_self_val.has_value()) {
                solved_args[0] = maybe_self_val;
            }
            const HirSize arg_cnt = total_args - std::min(total_args, implicit_self_offset);
            const HirSize param_cnt = is_fn_decl ? gen_fn_node->stmt.fn_decl->params.len : arg_cnt;
            llvm::SmallVector<OptId<TypeId>> tids_by_param(param_cnt);
            tids_by_param.push_back(maybe_usable_into_tid);
            const auto eids_by_param = llvm::MutableArrayRef{solved_args}.take_back(arg_cnt);
            HeldOperands held{solver};
            for (const auto [i, maybe_step] : llvm::enumerate(deduction_steps_by_arg(
                     context, maybe_deduction_guide.as_id(), std::min(arg_cnt, param_cnt)))) {
                OptId<ExecId>& solved = eids_by_param[i];
                if (solved.empty()) {
                    const ast_expr_t* arg = exprs.start[i + implicit_self_offset - self_offset];
                    if (maybe_step.empty()) {
                        const auto maybe_tid
                            = is_fn_decl ? try_param_type_mid_deduction(
                                               context, solver.get_def_visitor(), func_did,
                                               maybe_deduction_guide.as_id(), explicit_args,
                                               gen_fn_node->stmt.fn_decl->params.start[i]->type,
                                               tids_by_param, eids_by_param)
                                         : OptTombId<TypeId>{};
                        issue |= maybe_tid.is_tomb();
                        if (!maybe_tid.has_value()) {
                            held.skip(arg, maybe_move_map);
                            continue;
                        }
                        solved = solve_arg(arg, maybe_tid.as_id());
                    } else if (!std::same_as<Solver, ComptExprSolver>
                               && context.deduction_step(maybe_step.as_id()).sub_idx
                                      == DeductionStep::ARG_VALUE) {
                        solved
                            = ComptExprSolver{solver.get_def_visitor()}.solve_expr(fid, scope, arg);
                    } else if (arg == &pack_tuple) {
                        solved = solve_arg(arg, {});
                    } else {
                        solved = presolve_for_deduction(solver, fid, scope, maybe_move_map, arg);
                    }
                    if (solved.empty()) {
                        issue = true;
                        if (maybe_step.empty()) {
                            context.force_link_diagnostic(
                                context.emplace_diagnostic_with_message_value(
                                    context.name_span_for_def(func_did), diag_code::declared_here,
                                    diag_type::note, DiagnosticSymbolBeforeMessage{.sid = fn_sid}));
                        }
                        continue;
                    }
                    solved = held.hold(solved.as_id(), arg);
                }
                tids_by_param[i] = solver.infer_type_from_exec(solved.as_id());
            }
            held.release();
            if (issue) {
                return {};
            }

            maybe_gen_args = try_generic_args_from_deduction_guide(
                context, solver.get_def_visitor(), maybe_deduction_guide.as_id(), tids_by_param,
                eids_by_param);
        }

        if (maybe_gen_args.has_value()) {
            const Span call_span{context, fid, expr};
            llvm::SmallVector<GenericArgId> respanned{};
            const auto deduced = context.gen_arg_id_slice(maybe_gen_args.as_id());
            for (auto idx = deduced.begin(); idx != deduced.end(); ++idx) {
                const GenericArgId gid = context.gen_arg_id(idx);
                const GenericArgValue value = context.gen_arg(gid).value;
                if (const auto* tid = std::get_if<TypeId>(&value)) {
                    const Type& ty = context.type(*tid);
                    respanned.push_back(context.emplace_generic_arg(
                        context.emplace_type(ty.value, call_span, ty.mut)));
                } else {
                    respanned.push_back(gid);
                }
            }
            maybe_gen_args = context.emplace_generic_arg_id_slice(context.freeze_id_vec(respanned));
        }

        if (maybe_gen_args.has_value() && !explicit_args.is_empty()) {
            maybe_gen_args = with_explicit_gen_args(
                context, explicit_args, context.gen_arg_id_slice(maybe_gen_args.as_id()));
        }

        // nothing left to deduce, so defaults fill the rest
        if (maybe_gen_args.empty() && deduced_params.is_empty()) {
            maybe_gen_args = context.try_with_default_gen_args(
                solver.get_def_visitor(), func_did, explicit_args, Span{context, fid, expr});
        }

        if (maybe_gen_args.empty()) {
            if (const auto& gen_fn_def = context.def(func_did);
                gen_fn_def.holds<DefGenericFunction>()
                && check_too_many_args(
                    exprs.len, gen_fn_def.as<DefGenericFunction>().param_cnt + implicit_self_offset,
                    maybe_self_val, fid, expr, exprs)) {
                context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                    context.name_span_for_def(func_did), diag_code::declared_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = fn_sid}));
                return {};
            }

            const auto d0 = context.emplace_diagnostic_with_message_value(
                Span{context, fid, expr}, diag_code::cannot_deduce_generic_paramters_for_function,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = fn_sid});
            const auto d1 = context.emplace_diagnostic_with_message_value(
                context.name_span_for_def(func_did), diag_code::declared_here_as_generic,
                diag_type::note, DiagnosticSymbolBeforeMessage{.sid = fn_sid});
            context.link_diagnostic(d0, d1);
            return {};
        }

        const OptId<DefId> maybe_gen_instant = context.try_generic_instantiation(
            solver.get_def_visitor(), func_did, maybe_gen_args.as_id(), Span{context, fid, expr});
        if (maybe_gen_instant.empty()) {
            return {};
        }
        func_did = maybe_gen_instant.as_id();
        params = context.def(maybe_gen_instant.as_id()).as<DefFunction>().params;
        HeldOperands held{solver};
        for (HirSize i = 0; i < exprs.len; ++i) {
            const HirSize p = i + self_offset;
            const OptId<TypeId> maybe_param_tid
                = p < params.len()
                      ? OptId<TypeId>{context.def(params.get(p)).as<DefVariable>().type_id}
                      : std::nullopt;
            OptId<ExecId> maybe_arg_eid{};
            if (solved_args[p].has_value()) {
                maybe_arg_eid = finish_presolved(solver, fid, scope, maybe_move_map, exprs.start[i],
                                                 solved_args[p].as_id(), maybe_param_tid);
            } else {
                maybe_arg_eid = solve_arg(exprs.start[i], maybe_param_tid);
            }
            if (maybe_arg_eid.empty()) {
                issue = true;
            } else {
                out_args.push_back(held.hold(maybe_arg_eid.as_id(), exprs.start[i]));
            }
            total_arg_cnt++;
        }
    } else {

        params = context.def(func_did).as<DefFunction>().params;
        HeldOperands held{solver};

        for (HirSize i = 0; i < exprs.len; i++) {
            const ast_expr_t* arg = exprs.start[i];

            const auto param_index = i + (maybe_self_val.has_value() ? 1 : 0);

            OptId<TypeId> maybe_into_tid = (param_index < params.len())
                                               ? OptId<TypeId>{context.def(params.get(param_index))
                                                                   .as<DefVariable>()
                                                                   .type_id}
                                               : std::nullopt;

            OptId<ExecId> maybe_arg_eid{};
            if (param_index >= params.len() && context.def(func_did).as<DefFunction>().variadic) {
                maybe_arg_eid
                    = solve_c_variadic_arg<Solver>(solver, fid, scope, maybe_move_map, arg);
            } else if (context.def(func_did).abi == abi_lang::c && maybe_into_tid.has_value()
                       && is_c_string_type(context, maybe_into_tid.as_id())) {
                maybe_arg_eid = solve_c_string_arg<Solver>(solver, fid, scope, maybe_move_map, arg,
                                                           maybe_into_tid.as_id());
            } else {
                maybe_arg_eid = solve_arg(arg, maybe_into_tid);
            }
            if (maybe_arg_eid.empty()) {
                issue = true;
            } else {
                out_args.push_back(held.hold(maybe_arg_eid.as_id(), exprs.start[i]));
            }
            total_arg_cnt++;
        }
    }

    held_self.release();

    // the args had to be solved, but there's no whole signature to check them against
    if (is_poisoned()) {
        return false;
    }

    const bool variadic_has_enough_args
        = context.def(func_did).as<DefFunction>().variadic
          && total_arg_cnt + (maybe_self_val.has_value() ? 1 : 0) >= params.len();
    if (!variadic_has_enough_args) {
        issue |= check_too_many_args(total_arg_cnt, params.len(), maybe_self_val, fid, expr, exprs);
    }

    // the receiver must fit its param like any other arg, besides being borrowed for a ref
    if (maybe_self_val.has_value() && !issue && params.len() != 0) {
        const auto maybe_checked = check_solved_exec_against<Solver>(
            context, auto_deref_ref(context, out_args[0], context.exec(out_args[0]).span),
            context.try_decay(context.def(params.get(0)).as<DefVariable>().type_id));
        if (maybe_checked.empty()) {
            issue = true;
        } else {
            out_args[0] = maybe_checked.as_id();
        }
    }

    if constexpr (!std::same_as<Solver, ComptExprSolver>) {
        if (maybe_self_val.has_value() && !issue && params.len() != 0) {
            const Type& self_param_ty
                = context.type(context.def(params.get(0)).as<DefVariable>().type_id);
            if (self_param_ty.holds<TypeRef>()) {
                const ExecId self_eid = out_args[0];
                const bool self_mut = context.ref_is_mut(self_param_ty);
                const bool copy_compt_self
                    = self_mut && context.exec(self_eid).compt && !context.is_lvalue(self_eid);
                const auto maybe_self_place
                    = solver.materialize(self_eid, self_mut, copy_compt_self);
                const auto maybe_borrow
                    = maybe_self_place.empty()
                          ? OptId<ExecId>{}
                          : try_checked_borrow(
                                context,
                                self_mut ? context.mark_as_mutated(maybe_self_place.as_id())
                                         : maybe_self_place.as_id(),
                                self_mut, context.exec(out_args[0]).span);
                if (maybe_borrow.empty()) {
                    issue = true;
                } else {
                    out_args[0] = maybe_borrow.as_id();
                }
            } else {
                const auto maybe_consumed = solver.consume(
                    LexicalCtx{.scope = scope, .map = maybe_move_map.as_id()}, out_args[0]);
                if (maybe_consumed.empty()) {
                    issue = true;
                } else {
                    out_args[0] = maybe_consumed.as_id();
                }
            }
        }
    }

    if (issue && context.diagnostic_count() > prior_diag_cnt) {
        auto d = context.emplace_diagnostic_with_message_value(
            context.name_span_for_def(func_did), diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = fn_sid});
        context.force_link_diagnostic(d);
    }

    for (HirSize p = 0; !issue && p < params.len() && p < out_args.size(); ++p) {
        const Def& param = context.def(params.get(p));
        if (!context.param_binds_generic(func_did, param.name)) {
            continue;
        }
        const OptId<DefId> maybe_gen
            = context.look_up_variable(context.scope_for_def(func_did), param.name);
        if (maybe_gen.empty() || !context.def(maybe_gen.as_id()).holds<DefVariable>()) {
            continue;
        }
        const auto bound = context.def(maybe_gen.as_id()).as<DefVariable>().compt_value;
        const Exec& arg = context.exec(out_args[p]);
        if (!arg.compt) {
            context.emplace_diagnostic(arg.span, diag_code::cannot_resolve_at_compt,
                                       diag_type::error);
            issue = true;
        } else if (bound.has_value()
                   && !implicit_equivalent_exec(context, out_args[p], bound.as_id())) {
            context.emplace_diagnostic(arg.span, diag_code::arg_does_not_match_bound_generic,
                                       diag_type::error);
            issue = true;
        }
    }

    // final guard before forwarding params -> execs
    if (issue || (out_args.size() != params.len() && !variadic_has_enough_args)) {
        return {}; // just in case
    }

    if (context.def(func_did).as<DefFunction>().posioned) {
        return {}; // already posioned so don't even try it
    }

    return true;
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId> solve_indirect_fn_call_impl(Solver& solver, FileId fid, ScopeId scope,
                                                        OptId<MoveMapId> maybe_move_map,
                                                        const ast_expr_t* expr, ExecId callee_eid) {
    Context& context = solver.get_context();
    const TypeId fn_ptr_tid = context.infer_type_from_exec(callee_eid).as_id();
    const IdSlice<TypeId> param_types = context.type(fn_ptr_tid).as<TypeFnPtr>().param_types;
    const ast_slice_of_exprs_t exprs = expr->expr.fn_call.args;

    bool issue = false;
    llvm::SmallVector<ExecId> arg_vec{};
    HeldOperands held{solver};
    for (HirSize i = 0; i < exprs.len; i++) {
        const OptId<TypeId> maybe_into_tid
            = (i < param_types.len()) ? OptId<TypeId>{context.type_id(param_types.get(i))}
                                      : std::nullopt;
        const OptId<ExecId> maybe_arg_eid
            = solve_expr_helper(solver, fid, scope, maybe_move_map, exprs.start[i], maybe_into_tid);
        if (maybe_arg_eid.empty()) {
            issue = true;
        } else {
            arg_vec.push_back(held.hold(maybe_arg_eid.as_id()));
        }
    }
    held.release();

    if (exprs.len != param_types.len()) {
        const SymbolId callee_sid = context.symbol_id(context.exec(callee_eid).span);
        if (param_types.len() == 0) {
            context.emplace_diagnostic_with_message_value(
                Span{context, fid, expr}, diag_code::takes_no_arguments, diag_type::error,
                DiagnosticSymbolBeforeMessage{.sid = callee_sid});
        } else {
            const Span span_of_interest
                = (exprs.len < param_types.len())
                      ? Span{context, fid, expr->last}
                      : Span::combine(Span{context, fid, exprs.start[0]->first},
                                      Span{context, fid, exprs.start[exprs.len - 1]->last});
            context.emplace_diagnostic_with_message_value(
                span_of_interest, diag_code::expected, diag_type::error,
                DiagnosticSymButGotSym{.leading = callee_sid,
                                       .sid1 = ExecConst{param_types.len()}.to_symbol_id(context),
                                       .sid2 = ExecConst{exprs.len}.to_symbol_id(context)});
        }
        return {};
    }
    if (issue) {
        return {};
    }

    const Span span{context, fid, expr};
    const ExecId call_eid = context.emplace_exec(
        ExecFnCall{.callee = callee_eid, .args = context.freeze_id_vec(arg_vec)}, span);
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        return call_eid;
    } else {
        return auto_deref_ref(context, call_eid, span);
    }
}

template <IsExprSolver Solver>
[[nodiscard]] std::optional<IdSlice<DefId>> pack_members_for(Solver& solver, ExecId value_eid,
                                                             Span span) {
    Context& context = solver.get_context();
    const auto maybe_tid = solver.infer_type_from_exec(value_eid);
    if (maybe_tid.empty()) {
        return std::nullopt;
    }
    const Type& ty = context.type(maybe_tid.as_id());
    if (!ty.holds<TypeStruct>()) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::cannot_expand_value_of_type, diag_type::error,
            DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()}));
        dl.link(context.emplace_diagnostic(span, diag_code::only_tuples_and_structs_can_be_expanded,
                                           diag_type::help));
        return std::nullopt;
    }
    const DefId struct_did
        = solver.get_def_visitor().visit_and_resolve_if_needed(ty.as<TypeStruct>().def_id);
    if (context.is_poisoned_aggregate(struct_did)) {
        return std::nullopt; // poisoned
    }
    if (context.non_copyable_cause_for_def(struct_did) == struct_did) {
        context.emplace_diagnostic(span, diag_code::cannot_expand_a_struct_with_a_destructor,
                                   diag_type::error);
        return std::nullopt;
    }
    return context.def(struct_did).as<DefStruct>().ordered_members;
}

template <IsExprSolver Solver>
[[nodiscard]] bool try_expand_pack_arg(Solver& solver, FileId fid, ScopeId scope,
                                       OptId<MoveMapId> maybe_move_map, const ast_expr_t* expand,
                                       llvm::SmallVectorImpl<ExecId>& out) {
    Context& context = solver.get_context();
    const ast_expr_t* inner = expand->expr.pack_expand.inner;
    OptId<ExecId> maybe_value{};
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        maybe_value = solver.solve_expr(fid, scope, inner);
    } else {
        maybe_value = solver.solve_place(
            fid, LexicalCtx{.scope = scope, .map = maybe_move_map.as_id()}, inner);
    }
    if (maybe_value.empty()) {
        return false;
    }
    const ExecId value_eid = maybe_value.as_id();
    const auto maybe_members = pack_members_for(solver, value_eid, Span{context, fid, inner});
    if (!maybe_members.has_value()) {
        return false;
    }
    const Span span{context, fid, expand};
    if (const Exec& value = context.exec(value_eid); value.compt && value.holds<ExecStructInit>()) {
        const IdSlice<ExecId> inits = value.as<ExecStructInit>().member_inits;
        for (HirSize i = 0; i < inits.len(); ++i) {
            const ExecValue member_value = context.exec(inits.get(i)).value;
            out.push_back(context.emplace_compt_exec(member_value, span));
        }
        return true;
    }
    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        context.emplace_diagnostic(span, diag_code::cannot_resolve_at_compt, diag_type::error);
        return false;
    } else {
        return solver.try_expand_runtime_pack(value_eid, maybe_members.value(), span, out);
    }
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_expanded_fn_call(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                       const ast_expr_t* expr, OptId<ExecId> maybe_self_val,
                       OptId<TypeId> maybe_into_tid) {
    const ast_slice_of_exprs_t args = expr->expr.fn_call.args;
    llvm::SmallVector<ExecId, 8> eids{};
    llvm::SmallVector<HirSize, 8> counts(args.len, 0);
    bool issue = false;
    for (size_t i = 0; i < args.len; ++i) {
        if (args.start[i]->type != AST_EXPR_PACK_EXPAND) {
            continue;
        }
        const size_t before = eids.size();
        if (!try_expand_pack_arg(solver, fid, scope, maybe_move_map, args.start[i], eids)) {
            issue = true;
            continue;
        }
        counts[i] = static_cast<HirSize>(eids.size() - before);
    }
    if (issue) {
        return {};
    }
    llvm::SmallVector<ast_expr_t, 8> elems{};
    llvm::SmallVector<ast_expr_t*, 8> expanded_args{};
    elems.reserve(eids.size());
    size_t next = 0;
    for (size_t i = 0; i < args.len; ++i) {
        ast_expr_t* arg = args.start[i];
        if (arg->type != AST_EXPR_PACK_EXPAND) {
            expanded_args.push_back(arg);
            continue;
        }
        for (HirSize k = 0; k < counts[i]; ++k) {
            expanded_args.push_back(&elems.emplace_back(make_presolved_arg(arg, eids[next++])));
        }
    }
    ast_expr_t call = *expr;
    call.expr.fn_call.args
        = ast_slice_of_exprs_t{.start = expanded_args.data(), .len = expanded_args.size()};
    return solve_fn_call_impl(solver, fid, scope, maybe_move_map, &call, maybe_self_val,
                              maybe_into_tid);
}

template <IsExprSolver Solver>
[[nodiscard]] OptId<ExecId>
solve_fn_call_impl(Solver& solver, FileId fid, ScopeId scope, OptId<MoveMapId> maybe_move_map,
                   const ast_expr_t* expr, OptId<ExecId> maybe_self_val,
                   OptId<TypeId> maybe_into_tid, OptId<DefId> maybe_known_func_did,
                   OptId<SymbolId> maybe_callable_sid) {
    assert(expr->type == AST_EXPR_FN_CALL);

    Context& context = solver.get_context();

    // record this now so we know better if we've previously generated diagnostics. this is
    // helpful for try_compt_fn_call(...)'s diagnostic propagation logic
    [[maybe_unused]] const auto prior_diag_cnt = context.diagnostic_count();

    if (const ast_slice_of_exprs_t args = expr->expr.fn_call.args;
        std::any_of(args.start, args.start + args.len,
                    [](const ast_expr_t* arg) { return arg->type == AST_EXPR_PACK_EXPAND; })) {
        return solve_expanded_fn_call(solver, fid, scope, maybe_move_map, expr, maybe_self_val,
                                      maybe_into_tid);
    }

    // try to find our function, instantiated generic function, or raw generic function (in this
    // case we must later deduce generic arguments)
    const std::optional<FuncLookUp> look_up_res
        = maybe_known_func_did.has_value()
              ? known_func_look_up(context, solver.get_def_visitor(), maybe_known_func_did.as_id())
              : try_fn_look_up_from_expr_impl(solver, fid, scope, maybe_move_map, expr,
                                              maybe_self_val, maybe_into_tid);

    // failure, so propogate up
    if (!look_up_res.has_value()) {
        return {};
    }

    // the look-up internally solved the whole call, so just return the result of that
    if (look_up_res->solved_in_look_up) {
        return look_up_res->maybe_solved_res;
    }

    if (look_up_res->maybe_indirect_callee.has_value()) {
        return solve_indirect_fn_call_impl(solver, fid, scope, maybe_move_map, expr,
                                           look_up_res->maybe_indirect_callee.as_id());
    }

    // our running func_did (this will only get updated henceforth if we deduce generic args for
    // a raw generic function)
    DefId func_did = look_up_res->func_did.as_id();

    llvm::SmallVector<ExecId> arg_vec{};
    const Span span{context, fid, expr};

    if (context.def(func_did).name == context.template symbol_id<"destruct">()) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(span, diag_code::cannot_explicitly_call_destruct,
                                           diag_type::error));
        dl.link(context.emplace_diagnostic(span, diag_code::use_drop_to_destruct_a_value_early,
                                           diag_type::help));
    }

    if constexpr (!std::same_as<Solver, ComptExprSolver>) {
        if (context.def(func_did).compt) {
            ComptExprSolver compt_solver{solver.get_def_visitor()};
            if (!try_fn_args_from_expr_and_preliminary_function_def_id_impl(
                    compt_solver, fid, scope, {}, expr, maybe_self_val, /*&*/ func_did,
                    look_up_res->needs_generic_deduction, /*&*/ arg_vec, maybe_into_tid,
                    look_up_res->partial_gen_args, maybe_callable_sid)) {
                return {};
            }
            return compt_solver.try_compt_fn_call(func_did, arg_vec, prior_diag_cnt, span);
        }
    }

    if (!try_fn_args_from_expr_and_preliminary_function_def_id_impl(
            solver, fid, scope, maybe_move_map, expr, maybe_self_val, /*&*/ func_did,
            look_up_res->needs_generic_deduction, /*&*/ arg_vec, maybe_into_tid,
            look_up_res->partial_gen_args, maybe_callable_sid)) {
        return {};
    }

    if constexpr (std::same_as<Solver, ComptExprSolver>) {
        return solver.try_compt_fn_call(func_did, arg_vec, prior_diag_cnt, span);
    } else {
        const ExecId callee_eid = emplace_fn_ptr_exec(
            context, func_did, Span{context, fid, expr->expr.fn_call.left_expr});
        return auto_deref_ref(
            context,
            context.emplace_exec(
                ExecFnCall{.callee = callee_eid, .args = context.freeze_id_vec(arg_vec)}, span),
            span);
    }
}

/// reads a solved compt subscript index (u64, or u32 on 32-bit targets)
[[nodiscard]] inline usize compt_subscript_idx(Context& context, ExecId idx_eid) {
    const ExecConst& idx_const = context.exec(idx_eid).as<ExecConst>();
    assert(idx_const.holds<u64>() || idx_const.holds<u32>());
    return idx_const.holds<u32>() ? usize{idx_const.as<u32>()} : idx_const.as<usize>();
}

/// issues an out of bounds error for a compt subscript, returns whether idx was out of bounds
[[nodiscard]] inline bool diag_if_compt_subscript_out_of_bounds(Context& context, usize idx,
                                                                size_t len, Span idx_span) {
    if (idx < len) {
        return false;
    }
    context.emplace_diagnostic_with_message_value(
        idx_span, diag_code::only_message_value_is_meaningful, diag_type::error,
        DiagnosticIdxOutOfBounds{.idx_sid = context.symbol_id(std::to_string(idx)),
                                 .length_sid = context.symbol_id(std::to_string(len))});
    return true;
}

/// folds a subscript into a compt list
[[nodiscard]] inline OptId<ExecId> fold_compt_list_subscript(Context& context, ExecId list_eid,
                                                             ExecId idx_eid, Span idx_span,
                                                             Span expr_span) {
    const Exec& list = context.exec(list_eid);
    const usize idx = compt_subscript_idx(context, idx_eid);
    if (diag_if_compt_subscript_out_of_bounds(context, idx, list.list_len(), idx_span)) {
        return {};
    }
    const Exec& elem_exec = context.exec(list.list_elem(context, idx));
    return context.emplace_exec(elem_exec.value, expr_span, true);
}

/// folds a subscript into a compt list literal for values of type str
[[nodiscard]] inline OptId<ExecId> fold_compt_str_subscript(Context& context, ExecId str_eid,
                                                            ExecId idx_eid, Span idx_span,
                                                            Span expr_span) {
    const SymbolId sid = context.exec(str_eid).as<ExecConst>().as<SymbolId>();
    const usize idx = compt_subscript_idx(context, idx_eid);
    const std::string_view sv = context.symbol(sid);
    if (diag_if_compt_subscript_out_of_bounds(context, idx, sv.size(), idx_span)) {
        return {};
    }
    return context.emplace_exec(ExecConst{static_cast<uint8_t>(sv.at(idx))}, expr_span, true);
}

/// the range of a `foo[start...end]` or `foo[start...=end]` subscript, or null for a plain index
[[nodiscard]] inline const ast_expr_t* slice_range_expr(const ast_expr_t* subexpr) {
    while (subexpr->type == AST_EXPR_GROUPING) {
        subexpr = subexpr->expr.grouping.expr;
    }
    if (subexpr->type == AST_EXPR_BINARY
        && (subexpr->expr.binary.op->type == TOK_ELLIPSE
            || subexpr->expr.binary.op->type == TOK_ELLIPSE_EQ)) {
        return subexpr;
    }
    return nullptr;
}

/// checks a compt slice range against itself and, when known, the sliced length; returns whether
/// the range is valid
[[nodiscard]] inline bool check_compt_slice_range(Context& context, usize start, usize end,
                                                  bool inclusive, std::optional<size_t> len,
                                                  Span start_span, Span end_span) {
    if (inclusive ? (start != 0 && start - 1 > end) : start > end) {
        context.emplace_diagnostic(Span::combine(start_span, end_span),
                                   diag_code::slice_range_starts_after_it_ends, diag_type::error);
        return false;
    }
    if (len.has_value() && (inclusive ? end >= *len : end > *len)) {
        context.emplace_diagnostic_with_message_value(
            end_span, diag_code::only_message_value_is_meaningful, diag_type::error,
            DiagnosticIdxOutOfBounds{.idx_sid = context.symbol_id(std::to_string(end)),
                                     .length_sid = context.symbol_id(std::to_string(*len))});
        return false;
    }
    return true;
}

/// folds a checked compt slice range [start, end_exclusive) of a compt list
[[nodiscard]] inline ExecId fold_compt_list_slice(Context& context, ExecId list_eid, usize start,
                                                  usize end_exclusive, Span span) {
    const Exec& list = context.exec(list_eid);
    const usize len = end_exclusive - start;
    if (len == 0) {
        return context.emplace_compt_exec(
            ExecListLiteral{.elems = {}, .elem_type_id = list.list_elem_tid()}, span);
    }
    if (list.holds<ExecArrayInit>()) {
        ExecArrayInit init = list.as<ExecArrayInit>();
        init.len = len;
        return context.emplace_compt_exec(init, span);
    }
    const ExecListLiteral lit = list.as<ExecListLiteral>();
    return context.emplace_compt_exec(
        ExecListLiteral{.elems = IdSlice<ExecId>{lit.elems.get(static_cast<HirSize>(start)),
                                                 static_cast<HirSize>(len)},
                        .elem_type_id = lit.elem_type_id},
        span);
}

/// folds a checked compt slice range [start, end_exclusive) of a compt str into a new interned str,
/// which codegen emits as its own NUL-terminated global
[[nodiscard]] inline ExecId fold_compt_str_slice(Context& context, ExecId str_eid, usize start,
                                                 usize end_exclusive, Span span) {
    const SymbolId sid = context.exec(str_eid).as<ExecConst>().as<SymbolId>();
    std::string sub{context.symbol(sid).substr(start, end_exclusive - start)};
    return context.emplace_compt_exec(ExecConst{context.symbol_id(sub)}, span);
}

/// true when eid is a compt str constant
[[nodiscard]] inline bool is_compt_str_const(Context& context, ExecId eid) {
    const Exec& exec = context.exec(eid);
    return exec.compt && exec.holds<ExecConst>() && exec.as<ExecConst>().holds<SymbolId>();
}

/// true when bt is an unsigned integral type (u8, u16, u32, u64)
[[nodiscard]] inline bool is_unsigned_builtin(builtin_type bt) {
    return bt == builtin_type::u8 || bt == builtin_type::u16 || bt == builtin_type::u32
           || bt == builtin_type::u64;
}

/// unary minus on an unsigned type is always illegal (compt or runtime), like rust; issues an
/// error naming the unsigned type + a help for how to get wrapping negation
inline void diag_unsigned_negation(Context& context, Span span, builtin_type bt) {
    auto d0 = context.emplace_diagnostic_with_message_value(
        span, diag_code::cannot_negate_value_of_unsigned_type, diag_type::error,
        DiagnosticSymbolAfterMessage{.sid = context.symbol_id(builtin_type_to_cstr(bt))});
    auto d1 = context.emplace_diagnostic(
        span, diag_code::for_wrapping_negation_subtract_from_zero_instead, diag_type::help);
    context.link_diagnostic(d0, d1);
}

/// error at the operator + linked note with the operand's type
inline void diag_invalid_unary_operand(Context& context, Span op_span, Span operand_span,
                                       TypeId operand_tid) {
    auto d0 = context.emplace_diagnostic(op_span, diag_code::invalid_operand_for_unary_expression,
                                         diag_type::error);
    auto d1 = context.emplace_diagnostic_with_message_value(
        operand_span, diag_code::value_is_of_type, diag_type::note,
        DiagnosticTypeAfterMessage{.tid = operand_tid});
    context.link_diagnostic(d0, d1);
}

} // namespace hir

#endif
