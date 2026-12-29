//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/run_time_solver.hpp"
#include "compiler/ast/expr.h"
#include "compiler/ast/stmt.h"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/expr_solver_common.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/matching.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/type_resolver.hpp"
#include "compiler/token.h"
#include <algorithm>
#include <bit>
#include <functional>
#include <optional>

namespace hir {

struct MoveExit {
    MoveMapId map;
    OptId<ExecId> body;
};

template <class F> static void for_each_move_eid(const Context& context, MoveResult res, F&& f) {
    if (res.holds<ExecId>()) {
        f(res.as<ExecId>());
        return;
    }
    if (res.holds<ExecIdSliceId>()) {
        for (const auto eidx : context.exec_id_slice(res.as<ExecIdSliceId>())) {
            f(context.exec_id(eidx));
        }
    }
}

static void write_back_moves(Context& context, MoveMapId parent, llvm::ArrayRef<MoveExit> children,
                             bool has_unchanged_path = false) {
    struct Merge {
        DefId did;
        llvm::SmallVector<ExecId> eids;
        HirSize reinits;
    };
    llvm::SmallVector<Merge> merges{};
    HirSize reaching = has_unchanged_path;
    for (const MoveExit child : children) {
        if (child.body.has_value() && definitely_diverges(context, child.body.as_id())) {
            continue;
        }
        ++reaching;
        context.move_map(child.map).for_each_local_move([&](DefId did, MoveResult res) {
            auto* it = std::ranges::find(merges, did, &Merge::did);
            if (it == merges.end()) {
                it = &merges.emplace_back(did, llvm::SmallVector<ExecId>{}, 0);
            }
            it->reinits += res.is_reinit();
            for_each_move_eid(context, res, [&it](ExecId eid) {
                if (std::ranges::find(it->eids, eid) == it->eids.end()) {
                    it->eids.push_back(eid);
                }
            });
        });
    }
    for (const auto& [did, eids, reinits] : merges) {
        if (eids.size() == 1) {
            context.move_map(parent).insert(did, eids.front());
        } else if (!eids.empty()) {
            const auto esid = context.emplace_exec_id_slice(context.freeze_id_vec(eids));
            context.move_map(parent).insert(did, esid);
        } else if (reinits == reaching) {
            context.move_map(parent).reinit(did);
        }
    }
}

static MoveMapId snapshot_moves(Context& context, MoveMapId from, MoveMapId until) {
    const MoveMapId snapshot = context.make_persistent_move_map(until);
    OptId<MoveMapId> curr = from;
    while (curr.has_value() && curr.as_id() != until) {
        context.move_map(curr.as_id()).for_each_local_move([&](DefId did, MoveResult res) {
            MoveMap& snap = context.move_map(snapshot);
            if (snap.local_move_for(did).holds<None>()) {
                snap.insert(did, res);
            }
        });
        curr = context.move_map(curr.as_id()).parent_map();
    }
    assert(curr.has_value());
    return snapshot;
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_expr(FileId fid, ScopeId scope,
                                                      const ast_expr_t* expr, TypeId into_tid) {
    return solve_expr(fid, LexicalCtx{.scope = scope, .map = context.make_persistent_move_map({})},
                      expr, into_tid);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_expr(FileId fid, ScopeId scope,
                                                      const ast_expr_t* expr) {
    return solve_expr(fid, LexicalCtx{.scope = scope, .map = context.make_persistent_move_map({})},
                      expr);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_expr(FileId fid, LexicalCtx lctx,
                                                      const ast_expr_t* expr) {
    const auto maybe_eid = handle_any_typed_expr(fid, lctx, expr);
    if (maybe_eid.empty()) {
        return {};
    }
    return consume(lctx, maybe_eid.as_id());
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_place(FileId fid, LexicalCtx lctx,
                                                       const ast_expr_t* expr) {
    while (expr->type == AST_EXPR_GROUPING) {
        expr = expr->expr.grouping.expr;
    }
    return handle_any_typed_expr(fid, lctx, expr);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_addressable(FileId fid, LexicalCtx lctx,
                                                             const ast_expr_t* expr) {
    while (expr->type == AST_EXPR_GROUPING) {
        expr = expr->expr.grouping.expr;
    }
    if (expr->type == AST_EXPR_ID) {
        return handle_any_id(fid, lctx, expr, true, {}, /*keep_compt_variable=*/true);
    }
    return handle_any_typed_expr(fid, lctx, expr);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::consume(LexicalCtx lctx, ExecId eid) {
    if (!context.is_lvalue(eid)) {
        return eid;
    }
    const auto maybe_tid = infer_type_from_exec(eid);
    if (maybe_tid.empty() || context.type_is_copyable(maybe_tid.as_id())) {
        return eid;
    }
    const Exec& exec = context.exec(eid);
    const Span span = exec.span;
    const auto maybe_did = context.try_def_for_exec(eid);
    if (!exec.holds<ExecVariable>() && !exec.holds<ExecAssignment>()) {
        context.emplace_diagnostic_with_message_value(
            span,
            exec.holds<ExecDeref>()
                ? diag_code::cannot_move_out_of_a_dereferenced_value_of_non_copyable_type
                : diag_code::cannot_move_out_of_a_member_or_element_of_non_copyable_type,
            diag_type::error, DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()});
        return {};
    }
    const DefId did = maybe_did.as_id();
    // a static outlives every scope, so nothing could track that it was moved
    if (const Def& def = context.def(did); (def.statik || def.top_level) && !def.compt) {
        context.emplace_diagnostic_with_message_value(
            span, diag_code::cannot_move_out_of_a_static_variable_of_non_copyable_type,
            diag_type::error, DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()});
        return {};
    }
    if (auto* const it = std::ranges::find(stmt_temps, did);
        it != stmt_temps.end() && exec.holds<ExecAssignment>() && !find_owned(did)->dropped) {
        const ExecId rvalue_eid = exec.as<ExecAssignment>().rhs;
        stmt_temps.erase(it);
        live_defs.erase(std::ranges::find(live_defs, did));
        return rvalue_eid;
    }
    const ExecId move_eid = context.emplace_exec(
        ExecMove{.moved_def = did, .exec = eid, .drop_flag = drop_flag_for(did)}, span);
    context.move_map(lctx.map).insert(did, move_eid);
    return move_eid;
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_expr(FileId fid, LexicalCtx lctx,
                                                      const ast_expr_t* expr,
                                                      OptId<TypeId> maybe_into_tid) {
    if (maybe_into_tid) {
        return solve_expr(fid, lctx, expr, maybe_into_tid.as_id());
    }
    return solve_expr(fid, lctx, expr);
}

[[nodiscard]] OptId<TypeId> RuntimeSolver::resolve_type(FileId fid, LexicalCtx lctx,
                                                        const ast_type_t* type) {
    return TypeResolver{context, def_visitor}.resolve_type(fid, lctx.scope, type);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_expr(FileId fid, LexicalCtx lctx,
                                                      const ast_expr_t* expr, TypeId into_tid) {
    if (context.type(into_tid).holds<TypeVar>()) {
        return solve_expr(fid, lctx, expr);
    }

    OptId<ExecId> maybe_eid{};

    switch (expr->type) {
        // ------------------ these are purely compt eval'd ------------------
    case AST_EXPR_COMPT:
    case AST_EXPR_STATIC_ASSERT:
    case AST_EXPR_DEFINED:
    case AST_EXPR_HAS_CONTRACT:
    case AST_EXPR_INFERABLE_AS:
    case AST_EXPR_TYPE_KIND_QUERY:
    case AST_EXPR_DIAGNOSTIC:
    case AST_EXPR_MEMBERS_OF:
    case AST_EXPR_STATICS_OF:
    case AST_EXPR_REFLECTED_ID:
    case AST_EXPR_REFLECTED_SCOPED_ID:
    case AST_EXPR_ALIGNOF:
    case AST_EXPR_SAME_TYPE:
    case AST_EXPR_SIZEOF:
    case AST_EXPR_TYPE_ID:
    case AST_EXPR_TYPE_TO_STR:
    case AST_EXPR_DEBUG:
    case AST_EXPR_VOID:
        return ComptExprSolver{def_visitor}.solve_expr(fid, lctx.scope, expr, into_tid);
        // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
    case AST_EXPR_IN_COMPT:
        maybe_eid = context.emplace_compt_exec(ExecComptConstant{false}, Span{context, fid, expr});
        break;
    case AST_EXPR_LITERAL:
        maybe_eid = handle_literal(fid, expr, into_tid); // tries conversion if possible internally
        break;
    case AST_EXPR_ID:
        maybe_eid = handle_any_id(fid, lctx, expr, true, into_tid);
        break;
    case AST_EXPR_GENERIC_ID:
        maybe_eid = handle_any_generic_id(fid, lctx, expr);
        break;
    case AST_EXPR_STRUCT_INIT:
        maybe_eid = handle_struct_or_union_init(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_LIST_LITERAL:
        maybe_eid = handle_list_literal(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_ARRAY_INIT:
        maybe_eid = solve_array_init_impl(*this, fid, lctx.scope, lctx.map, expr, into_tid);
        break;
    case AST_EXPR_GROUPING:
        maybe_eid = handle_grouping(fid, lctx, expr, {});
        break;
    case AST_EXPR_TUPLE_INIT:
        maybe_eid = handle_tuple_init(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_BORROW:
        maybe_eid = handle_borrow(fid, lctx, expr);
        break;
    case AST_EXPR_PRE_UNARY:
        maybe_eid = handle_preunary(fid, lctx, expr);
        break;
    case AST_EXPR_POST_UNARY:
        maybe_eid = handle_postunary(fid, lctx, expr);
        break;
    case AST_EXPR_ADDR_OF:
        maybe_eid = handle_addr_of(fid, lctx, expr);
        break;
    case AST_EXPR_PACK_EXPAND:
    case AST_EXPR_PACK_ELEM:
        maybe_eid = handle_any_typed_expr(fid, lctx, expr);
        break;
    case AST_EXPR_PTR_WRITE:
        maybe_eid = handle_ptr_write(fid, lctx, expr);
        break;
    case AST_EXPR_PTR_READ:
        maybe_eid = handle_ptr_read(fid, lctx, expr);
        break;
    case AST_EXPR_FORGET:
        maybe_eid = handle_forget(fid, lctx, expr);
        break;
    case AST_EXPR_FORWARD:
        maybe_eid = handle_forward(fid, lctx, expr);
        break;
    case AST_EXPR_TUDU:
    case AST_EXPR_PANIC:
        maybe_eid = handle_panic(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_ASSERT:
        maybe_eid = handle_assert(fid, lctx, expr);
        break;
    case AST_EXPR_BINARY:
        maybe_eid = handle_binary_expr(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_SUBSCRIPT:
        maybe_eid = handle_subscript(fid, lctx, expr);
        break;
    case AST_EXPR_FN_CALL:
        maybe_eid = handle_fn_call(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_MATCH:
        maybe_eid = handle_match(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_TERNARY_IF:
        maybe_eid = handle_ternary_if(fid, lctx, expr, into_tid);
        break;
    case AST_EXPR_CLOSURE:
        maybe_eid = handle_closure(fid, lctx, expr);
        break;
    case AST_EXPR_TRY:
        maybe_eid = handle_try(fid, lctx, expr);
        break;
    case AST_EXPR_BLOCK:
        diag_not_yet_implemented(Span{context, fid, expr});
        break;
    case AST_EXPR_STRUCT_MEMBER_INIT:
    case AST_EXPR_VARIANT_DECOMP:
    case AST_EXPR_MATCH_BRANCH:
    case AST_EXPR_ELSE_MATCH_PATTERN:
    case AST_EXPR_TYPE:
    case AST_EXPR_INVALID:
        break;
    }

    if (maybe_eid.empty()) {
        return {};
    }

    // empty list literal is not inferable as an array, so do this here
    if (const auto& exec = context.exec(maybe_eid.as_id());
        exec.holds<ExecListLiteral>() && !exec.as<ExecListLiteral>().len()
        && context.type(into_tid).holds<TypeArr>()) {
        return maybe_eid;
    }

    if (context.exec(maybe_eid.as_id()).holds<ExecConst>()) {
        if (const auto maybe_conv = context.try_convert_to(maybe_eid.as_id(), into_tid)) {
            maybe_eid = maybe_conv;
        }
    }
    auto maybe_tid = context.infer_type_from_exec(maybe_eid.as_id());
    if (maybe_tid.empty()) {
        return {};
    }
    if (const auto maybe_slice_tid = array_to_slice_tid(context, maybe_tid.as_id(), into_tid)) {
        maybe_eid = emplace_slice(context, maybe_eid.as_id(), {}, maybe_slice_tid.as_id(),
                                  context.exec(maybe_eid.as_id()).span);
        if (maybe_eid.empty()) {
            return {};
        }
        maybe_tid = maybe_slice_tid;
    }
    if (!context.assignable_and_inferable_from_type_to(maybe_tid.as_id(), into_tid)) {
        // the wrapped value still has to be consumed, like it is below for the unwrapped case
        bool consume_failed = false;
        const auto maybe_wrapped = try_implicit_variant_wrap(
            context, maybe_eid.as_id(), into_tid, [&](ExecId eid) -> OptId<ExecId> {
                const auto maybe_consumed = consume(lctx, eid);
                consume_failed = maybe_consumed.empty();
                return maybe_consumed;
            });
        if (maybe_wrapped || consume_failed) {
            return maybe_wrapped; // consume already diagnosed on failure
        }
        context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = maybe_tid.as_id(), .to = into_tid});
        const Type& into_ty = context.type(into_tid);

        // recommend a borrow
        if (into_ty.holds<TypeRef>() && into_ty.try_inner().has_value()
            && (context.is_lvalue(maybe_eid.as_id())
                || (context.exec(maybe_eid.as_id()).compt && !context.ref_is_mut(into_ty)))
            && context.assignable_and_inferable_from_type_to(maybe_tid.as_id(),
                                                             into_ty.as<TypeRef>().decayed)) {

            context.prev_diagnostic()->value = DiagnosticInfoValue{
                DiagnosticSubCode{.sub_code = diag_code::did_you_mean_to_borrow}};

            const Exec& exec = context.exec(maybe_eid.as_id());
            std::string replacement_str{'&'};
            if (context.ref_is_mut(into_ty)) {
                replacement_str += "mut ";
            }
            replacement_str += context.symbol(context.symbol_id(exec.span));

            context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                exec.span, diag_code::replace_with, diag_type::help,
                DiagnosticSymbolAfterMessage{
                    .sid = context.symbol_id(replacement_str),
                }));
        }
        const Exec& exec = context.exec(maybe_eid.as_id());

        // recommend ^mut over ^
        if (exec.holds<ExecAddrOf>() && !exec.as<ExecAddrOf>().mut && !exec.span.is_generated()
            && into_ty.holds<TypePtr>() && context.type(into_ty.as<TypePtr>().inner).mut) {
            std::string replacement_str{"^mut "};
            replacement_str += context.exec(exec.as<ExecAddrOf>().addressed).span.as_sv(context);
            context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                exec.span, diag_code::replace_with, diag_type::help,
                DiagnosticSymbolAfterMessage{.sid = context.symbol_id(replacement_str)}));
        }
        // recommend an address of
        else if (into_ty.holds<TypePtr>() && into_ty.try_inner().has_value()
                 && context.is_lvalue(maybe_eid.as_id())
                 && context.assignable_and_inferable_from_type_to(maybe_tid.as_id(),
                                                                  into_ty.try_inner().as_id())) {

            context.prev_diagnostic()->value = DiagnosticInfoValue{
                DiagnosticSubCode{.sub_code = diag_code::did_you_mean_to_take_the_address}};

            std::string replacement_str{'^'};
            replacement_str += context.symbol(context.symbol_id(exec.span));

            context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                exec.span, diag_code::replace_with, diag_type::help,
                DiagnosticSymbolAfterMessage{
                    .sid = context.symbol_id(replacement_str),
                }));
        }
        // recommend a cast
        else if (context.type_castable_to(maybe_tid.as_id(), into_tid) && !exec.compt) {
            context.prev_diagnostic()->value = DiagnosticInfoValue{
                DiagnosticSubCode{.sub_code = diag_code::did_you_mean_to_cast}};
            if (!exec.span.is_generated()) {
                std::string str{};
                if (exec.holds_any_of<ExecBinary, ExecAssignment, ExecCompoundAssignment,
                                      ExecTernaryIf>()) {
                    str += '(';
                }
                str += exec.span.as_sv(context);
                if (exec.holds_any_of<ExecBinary, ExecAssignment, ExecCompoundAssignment,
                                      ExecTernaryIf>()) {
                    str += ')';
                }
                str += " as ";
                if (into_ty.mut && !into_ty.holds<TypeRef>()) {
                    str += into_ty.holds<TypeBuiltin>()
                               ? type_to_string(context, context.type_for_builtin(
                                                             into_ty.as<TypeBuiltin>().type))
                               : type_to_string(context, context.emplace_type(into_ty.value,
                                                                              into_ty.span, false));
                } else {
                    str += type_to_string(context, into_tid);
                }
                context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                    exec.span, diag_code::replace_with, diag_type::help,
                    DiagnosticSymbolAfterMessage{.sid = context.symbol_id(str)}));
            }
        }

        return {};
    }

    return consume(lctx, maybe_eid.as_id());
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_block_requiring_return(FileId fid, LexicalCtx lctx,
                                                                        ast_slice_of_stmts_t stmts,
                                                                        Span span) {
    return solve_block(fid, lctx, stmts, span, true);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_block(FileId fid, LexicalCtx lctx,
                                                       const ast_stmt_t* stmt,
                                                       bool require_return) {
    assert(stmt->type == AST_STMT_BLOCK);
    return solve_block(fid, lctx, stmt->stmt.block.stmts, Span{context, fid, stmt}, require_return);
}

[[nodiscard]] OptId<GenericArgIdSliceId>
RuntimeSolver::lower_generic_args(FileId fid, ScopeId scope, ast_slice_of_generic_args_t gen_args,
                                  bool need_layout_info) {
    return ComptExprSolver{def_visitor}.lower_generic_args(fid, scope, gen_args, need_layout_info);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::solve_block(FileId fid, LexicalCtx parent_lctx,
                                                       ast_slice_of_stmts_t stmts, Span block_span,
                                                       bool require_return) {

    InProgressBlock in_prog_block{};

    LexicalCtx curr_lctx{.scope = context.make_small_scope(parent_lctx.scope, block_span),
                         .map = parent_lctx.map};

    bool hit_block_terminator{false};

    const auto must_return
        = [this, require_return]() { return this->return_tid.has_value() && require_return; };

    for (auto i = 0uz; i < stmts.len; ++i) {
        const auto maybe_eid = handle_stmt(fid, curr_lctx, in_prog_block, stmts.start[i]);

        // if this is the last statement (and we didn't already see a (premature) return) and we're
        // expecting a return type
        if (!hit_block_terminator && i == stmts.len - 1 && must_return()
            && (maybe_eid.empty()
                || (maybe_eid.has_value() && !definitely_returns(context, maybe_eid.as_id())))) {

            Span span{context, fid, stmts.start[i]};

            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                span, diag_code::function_may_not_return_a_value_in_all_control_flow_paths,
                diag_type::error));
            link_return_type_note(dl);
            dl.link(context.emplace_diagnostic(
                span, diag_code::end_function_body_with_a_return_statement, diag_type::help));
        }

        if (maybe_eid.empty()) {
            continue;
        }

        // update this so we don't get annoying repetitive diagnostics (we don't want to see a dead
        // code warning AND that function_may_not_return_a_value_in_all_control_flow_paths
        // diagnostic nor do we want to see this more than once after the first premature return)
        if (!hit_block_terminator && maybe_eid.has_value()
            && (context.exec(maybe_eid.as_id())
                    .holds_any_of<ExecReturn, ExecJump, ExecYield, ExecPanic>()
                || (context.exec(maybe_eid.as_id()).holds<ExecLoop>()
                    && definitely_returns(context, maybe_eid.as_id())))) {

            hit_block_terminator = true;

            if (i < stmts.len - 1) {
                // span is all statements following the CURRENT return statement (that's why it's i
                // + 1, and this is safe since we know i<len-1)
                Span span{context, fid, stmts.start[i + 1]->first,
                          stmts.start[stmts.len - 1]->last};

                DiagLinker dl{context};
                dl.link(context.emplace_diagnostic(
                    span, diag_code::code_is_unreachable_following_a_block_terminating_statement,
                    diag_type::error));
                dl.link(context.emplace_diagnostic(Span{context, fid, stmts.start[i]},
                                                   diag_code::block_terminating_statement_here,
                                                   diag_type::note));
            }
        }
    }

    if (!stmts.len) {
        if (must_return()) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                block_span, diag_code::function_may_not_return_a_value_in_all_control_flow_paths,
                diag_type::error));
            link_return_type_note(dl);
            dl.link(context.emplace_diagnostic(
                block_span, diag_code::end_function_body_with_a_return_statement, diag_type::help));
        } else {
            context.emplace_diagnostic(block_span, diag_code::empty_block_does_nothing,
                                       diag_type::warning);
        }
    }

    return emplace_block_exec(in_prog_block, curr_lctx, block_span);
}

OptId<ExecId> RuntimeSolver::handle_use(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_USE);
    def_visitor.resolve_use_stmt(fid, lctx.scope, stmt);
    return {};
}

void RuntimeSolver::ban_returning_ref_to_local(ExecId returnee_eid) {
    ExecId eid = returnee_eid;
    while (context.exec(eid).holds<ExecCast>()) {
        eid = context.exec(eid).as<ExecCast>().exec;
    }
    ExecId borrowee_eid{};
    if (const Exec& returnee = context.exec(eid); returnee.holds<ExecBorrow>()) {
        borrowee_eid = returnee.as<ExecBorrow>().borrowee;
    } else if (returnee.holds<ExecSlice>()) {
        // only slices viewing an array point into the array's own storage
        borrowee_eid = returnee.as<ExecSlice>().base;
        const auto maybe_base_tid = context.infer_type_from_exec(borrowee_eid);
        if (maybe_base_tid.empty() || !context.type(maybe_base_tid.as_id()).holds<TypeArr>()) {
            return;
        }
    } else {
        return;
    }
    // only flag borrows whose storage lives in the variable itself: walk members & array
    // subscripts down to the root variable
    //
    // - bail on derefs and slice subscripts since those point at storage owned
    // elsewhere
    for (ExecId curr = borrowee_eid;;) {
        const Exec& e = context.exec(curr);
        if (e.holds<ExecMemberAccess>()) {
            curr = e.as<ExecMemberAccess>().owner;
        } else if (e.holds<ExecSubscript>()) {
            curr = e.as<ExecSubscript>().base;
            const auto maybe_base_tid = context.infer_type_from_exec(curr);
            if (maybe_base_tid.empty() || !context.type(maybe_base_tid.as_id()).holds<TypeArr>()) {
                return;
            }
        } else if (e.holds<ExecVariable>()) {
            break;
        } else {
            return;
        }
    }

    const auto maybe_did = context.try_def_for_exec(borrowee_eid);
    if (maybe_did.empty()) {
        return;
    }
    const DefId did = maybe_did.as_id();
    if (!owns(did)) {
        return;
    }

    DiagLinker dl{context};
    dl.link(context.emplace_diagnostic(context.exec(returnee_eid).span,
                                       diag_code::cannot_return_a_reference_to_a_local_variable,
                                       diag_type::error));
    const Def& def = context.def(did);
    dl.link(context.emplace_diagnostic_with_message_value(
        def.span, diag_code::declared_here, diag_type::note,
        DiagnosticSymbolBeforeMessage{.sid = def.name}));
}

OptId<ExecId> RuntimeSolver::handle_return(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                           const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_RETURN);

    if (std::exchange(deducing_return, false) && stmt->stmt.return_stmt.expr) {
        const auto maybe_value_eid = solve_expr(fid, lctx, stmt->stmt.return_stmt.expr);
        if (maybe_value_eid.has_value()) {
            deduce_return_type(maybe_value_eid.as_id());
            ban_returning_ref_to_local(maybe_value_eid.as_id());
        }
        return push_return(block, lctx, maybe_value_eid, Span{context, fid, stmt});
    }

    if (this->return_tid.has_value()) {
        if (!stmt->stmt.return_stmt.expr) {
            DiagLinker dl{context};

            dl.link(context.emplace_diagnostic(Span{context, fid, stmt},
                                               diag_code::function_expected_return_value,
                                               diag_type::error));
            link_return_type_note(dl);
        } else {
            const auto maybe_value_eid
                = solve_expr(fid, lctx, stmt->stmt.return_stmt.expr, this->return_tid);
            if (maybe_value_eid.has_value()) {
                ban_returning_ref_to_local(maybe_value_eid.as_id());
            }
            return push_return(block, lctx, maybe_value_eid, Span{context, fid, stmt});
        }
    } else {
        if (stmt->stmt.return_stmt.expr) {
            const auto maybe_value_eid = solve_expr(fid, lctx, stmt->stmt.return_stmt.expr);
            if (maybe_value_eid.has_value()) {
                const auto maybe_value_tid = infer_type_from_exec(maybe_value_eid.as_id());
                if (maybe_value_tid.has_value()
                    && context.type(maybe_value_tid.as_id()).holds<TypeBuiltin>()
                    && context.type(maybe_value_tid.as_id()).as<TypeBuiltin>().type
                           == builtin_type::voidd) {
                    return push_return(block, lctx, maybe_value_eid, Span{context, fid, stmt});
                }
            }
            DiagLinker dl{context};
            const ast_expr_t* expr = stmt->stmt.return_stmt.expr;
            dl.link(context.emplace_diagnostic(Span{context, fid, expr},
                                               diag_code::function_does_not_return_a_value,
                                               diag_type::error));
            Span span{context, fid, expr};
            dl.link(context.emplace_diagnostic_with_message_value(
                span, diag_code::remove, diag_type::help,
                DiagnosticSymbolAfterMessage{context.symbol_id(span)}));
        }
    }
    return push_return(block, lctx, {}, Span{context, fid, stmt});
}

OptId<ExecId> RuntimeSolver::handle_stmt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                         const ast_stmt_t* stmt, storage storage, compt compt,
                                         uint8_t align) {
    const size_t temps_depth = stmt_temps.size();
    const size_t exec_pos = block.execs.size();
    const auto maybe_eid = handle_stmt_impl(fid, lctx, block, stmt, storage, compt, align);
    InProgressBlock resets{};
    push_flag_resets(resets, temps_depth, Span{context, fid, stmt});
    block.execs.insert(block.execs.begin() + static_cast<ptrdiff_t>(exec_pos), resets.execs.begin(),
                       resets.execs.end());
    finish_stmt_temps(block, lctx, temps_depth, maybe_eid);
    return maybe_eid;
}

void RuntimeSolver::finish_stmt_temps(InProgressBlock& block, LexicalCtx lctx, size_t depth,
                                      OptId<ExecId> stmt_eid) {
    if (stmt_temps.size() == depth) {
        return;
    }
    const llvm::ArrayRef<DefId> temps = llvm::ArrayRef<DefId>{stmt_temps}.drop_front(depth);
    if (stmt_eid.empty() || !definitely_diverges(context, stmt_eid.as_id())) {
        push_drops(block, temps, lctx.map, context.def(temps.back()).span);
    }
    for (const DefId did : temps) {
        if (const auto it = std::find(live_defs.rbegin(), live_defs.rend(), did);
            it != live_defs.rend()) {
            live_defs.erase(std::next(it).base());
        }
    }
    stmt_temps.resize(depth);
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::materialize(ExecId eid, bool mut, bool movable) {
    const Exec& exec = context.exec(eid);
    const Span span = exec.span;
    if (!movable && (context.is_lvalue(eid) || exec.compt)) {
        return eid;
    }
    const auto maybe_tid = infer_type_from_exec(eid);
    if (maybe_tid.empty()) {
        return {};
    }
    const bool needs_drop = !context.type_is_copyable(maybe_tid.as_id());
    const bool conditional = needs_drop && conditional_depth;
    const Type& ty = context.type(maybe_tid.as_id());
    const TypeId tid
        = mut && !ty.mut ? context.emplace_type(ty.value, ty.span, true) : maybe_tid.as_id();
    const DefId did = context.register_def(context.symbol_id<"tmp">(), false, false, 0, span,
                                           nullptr, DefVariable{.type_id = tid});
    context.promote_mention_state_of(did, Def::mention_state::used_and_mutated);
    locals.push_back(did);
    if (needs_drop) {
        live_defs.push_back(did);
        stmt_temps.push_back(did);
        push_owned(Owned{
            .did = did, .init = {}, .lhs = {}, .rhs = {}, .flag = {}, .conditional = conditional});
    }
    return context.emplace_exec(
        ExecAssignment{.lhs
                       = context.emplace_exec(ExecVariable{.def_id = did, .type_id = tid}, span),
                       .rhs = eid,
                       .drop_flag = needs_drop && (movable || conditional) ? drop_flag_for(did)
                                                                           : OptId<DefId>{}},
        span);
}

std::optional<RuntimeSolver::HeldOperand> RuntimeSolver::hold_operand(ExecId eid) {
    const Exec& exec = context.exec(eid);
    const Span span = exec.span;
    if (exec.compt || context.is_lvalue(eid)) {
        return std::nullopt;
    }
    const auto maybe_tid = infer_type_from_exec(eid);
    if (maybe_tid.empty() || context.type_is_copyable(maybe_tid.as_id())) {
        return std::nullopt;
    }
    const TypeId tid = maybe_tid.as_id();
    const DefId tmp = context.register_def(context.symbol_id<"operand">(), false, false, 0, span,
                                           nullptr, DefVariable{.type_id = tid});
    locals.push_back(tmp);
    live_defs.push_back(tmp);
    const ExecId var = context.emplace_exec(ExecVariable{.def_id = tmp, .type_id = tid}, span);
    const ExecId init = context.emplace_exec(ExecAssignment{.lhs = var, .rhs = eid}, span);
    return HeldOperand{.value = eid,
                       .held = context.emplace_exec(ExecMove{.moved_def = tmp, .exec = init}, span),
                       .tmp = tmp};
}

void RuntimeSolver::release_operand(const HeldOperand& operand) {
    live_defs.erase(std::ranges::find(live_defs, operand.tmp));
    if (context.mention_state_of(operand.tmp) == Def::mention_state::unused) {
        const ExecValue value = context.exec(operand.value).value;
        context.replace_exec_value(operand.held, value);
        locals.erase(std::ranges::find(locals, operand.tmp));
    }
    context.promote_mention_state_of(operand.tmp, Def::mention_state::used_and_mutated);
}

void RuntimeSolver::skip_operand(const ast_expr_t* expr, MoveMapId map, bool first) {
    if (first) {
        skipped.push_back(SkippedOperands{.map = map});
    }
    const DefId marker = context.register_def(
        context.symbol_id<"skipped operand">(), false, false, 0, Span::generated(), nullptr,
        DefVariable{.type_id = context.type_for_builtin(builtin_type::voidd)});
    context.promote_mention_state_of(marker, Def::mention_state::used_and_mutated);
    live_defs.push_back(marker);
    skipped.back().operands.emplace_back(expr, marker);
}

void RuntimeSolver::finish_skipping() {
    auto& group = *std::find_if(skipped.rbegin(), skipped.rend(),
                                std::mem_fn(&SkippedOperands::solving_later_ones));
    group.solving_later_ones = false;
    for (const DefId marker : llvm::make_second_range(group.operands)) {
        live_defs.erase(std::ranges::find(live_defs, marker));
    }
    // these aren't live yet when a skipped operand is evaluated
    for (EarlyOperand& early : group.early) {
        llvm::erase_if(early.live_defs,
                       [this](DefId did) { return !llvm::is_contained(live_defs, did); });
        llvm::erase_if(live_defs,
                       [&](DefId did) { return llvm::is_contained(early.live_defs, did); });
    }
}

MoveMapId RuntimeSolver::note_early_operand(ExecId eid, MoveMapId moves, size_t live_depth) {
    skipped.back().early.push_back(EarlyOperand{
        .value = eid,
        .moves = moves,
        .uses = std::exchange(skipped.back().uses, {}),
        .live_defs = llvm::SmallVector<DefId>{llvm::drop_begin(live_defs, live_depth)}});
    return context.make_persistent_move_map(moves);
}

bool RuntimeSolver::reach_early_operand(ExecId eid, MoveMapId map) {
    for (SkippedOperands& group : skipped) {
        auto* const it = llvm::find_if(group.early, [eid](auto& e) { return e.value == eid; });
        if (it == group.early.end()) {
            continue;
        }
        const EarlyOperand early = *it;
        group.early.erase(it);
        live_defs.append(early.live_defs);
        if (!llvm::all_of(early.uses, [&](ExecId var) { return check_not_moved(var, map); })) {
            return false;
        }
        context.move_map(early.moves).for_each_local_move([&](DefId did, MoveResult res) {
            context.move_map(map).insert(did, res);
        });
    }
    return true;
}

void RuntimeSolver::settle_skipped_operand(const ast_expr_t* expr, size_t live_depth) {
    for (SkippedOperands& group : skipped) {
        auto* const it = llvm::find_if(group.operands, [expr](auto& o) { return o.first == expr; });
        if (it == group.operands.end()) {
            continue;
        }
        const DefId marker = it->second;
        group.operands.erase(it);
        // the rest wait until nothing else can move them
        llvm::erase_if(group.drops, [&](const DeferredDrop& drop) {
            if (drop.did != marker && !group.operands.empty()) {
                return false;
            }
            InProgressBlock block{};
            push_drops(block,
                       drop.did == marker ? llvm::ArrayRef<DefId>{live_defs}.drop_front(live_depth)
                                          : llvm::ArrayRef<DefId>{drop.did},
                       group.map, drop.span);
            const ExecId block_eid = emplace_block_exec(
                block, LexicalCtx{.scope = context.root_scope(), .map = group.map}, drop.span);
            context.set_reserved_exec_value(drop.reserved, context.exec(block_eid).value);
            return true;
        });
    }
    llvm::erase_if(skipped, [](const SkippedOperands& group) {
        return group.operands.empty() && group.early.empty();
    });
}

[[nodiscard]] static ExecDeref member_read(Context& context, ExecId owner, DefId member,
                                           Span span) {
    const ExecId member_eid
        = context.emplace_exec(ExecMemberAccess{.owner = owner, .member = member}, span);
    return ExecDeref{.dereferenced = context.emplace_exec(
                         ExecAddrOf{.addressed = member_eid, .mut = false}, span),
                     .mut = false,
                     .read = true};
}

bool RuntimeSolver::try_expand_runtime_pack(ExecId place_eid, IdSlice<DefId> members, Span span,
                                            llvm::SmallVectorImpl<ExecId>& out) {
    if (members.is_empty()) {
        if (!context.is_lvalue(place_eid) && !context.exec(place_eid).compt) {
            context.emplace_diagnostic(span, diag_code::cannot_expand_an_empty_temporary,
                                       diag_type::error);
            return false;
        }
        return true;
    }
    const auto maybe_tid = infer_type_from_exec(place_eid);
    if (maybe_tid.empty()) {
        return false;
    }
    const TypeId tid = maybe_tid.as_id();
    const DefId did = context.register_def(context.symbol_id<"pack">(), false, false, 0, span,
                                           nullptr, DefVariable{.type_id = tid});
    context.promote_mention_state_of(did, Def::mention_state::used_and_mutated);
    locals.push_back(did);
    const ExecId reserved = context.reserve_exec(span);
    pending_pack_moves.push_back(PendingPackMove{.reserved = reserved,
                                                 .place = place_eid,
                                                 .tmp = did,
                                                 .tid = tid,
                                                 .member = context.def_id(members.get(0)),
                                                 .span = span});
    out.push_back(reserved);
    for (HirSize i = 1; i < members.len(); ++i) {
        const ExecId var = context.emplace_exec(ExecVariable{.def_id = did, .type_id = tid}, span);
        out.push_back(context.emplace_exec(
            member_read(context, var, context.def_id(members.get(i)), span), span));
    }
    return true;
}

OptId<ExecId> RuntimeSolver::resolve_pack_elem(LexicalCtx lctx, const ast_expr_t* expr) {
    const ExecId eid{expr->expr.pack_elem.presolved};
    if (!reach_early_operand(eid, lctx.map)) {
        return {};
    }
    auto* const it = std::ranges::find_if(
        pending_pack_moves, [eid](const PendingPackMove& p) { return p.reserved == eid; });
    if (it == pending_pack_moves.end()) {
        return eid;
    }
    const PendingPackMove pending = *it;
    pending_pack_moves.erase(it);
    const auto maybe_value = consume(lctx, pending.place);
    if (maybe_value.empty()) {
        return {};
    }
    const ExecId var = context.emplace_exec(
        ExecVariable{.def_id = pending.tmp, .type_id = pending.tid}, pending.span);
    const ExecId assign = context.emplace_exec(
        ExecAssignment{.lhs = var, .rhs = maybe_value.as_id()}, pending.span);
    context.set_reserved_exec_value(pending.reserved,
                                    member_read(context, assign, pending.member, pending.span));
    return pending.reserved;
}

OptId<ExecId> RuntimeSolver::handle_stmt_impl(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                              const ast_stmt_t* stmt, storage storage, compt compt,
                                              uint8_t align) {

    switch (stmt->type) {
    case AST_STMT_USE:
        return handle_use(fid, lctx, stmt);
    case AST_STMT_RETURN:
        return handle_return(fid, lctx, block, stmt);
    case AST_STMT_COMPT_MODIFIER:
        return handle_compt(fid, lctx, block, stmt, align);
    case AST_STMT_STATIC_MODIFIER:
        return handle_static(fid, lctx, block, stmt, storage, compt, align);
    case AST_STMT_ALIGNAS_MODIFIER:
        return handle_alignas(fid, lctx, block, stmt, storage, compt, align);
    case AST_STMT_MAYBE_ZERO_SIZED_MODIFIER:
        context.emplace_diagnostic(Span{context, fid, stmt->first},
                                   diag_code::maybe_zero_sized_only_applies_to_struct_members,
                                   diag_type::error);
        return handle_stmt(fid, lctx, block, stmt->stmt.maybe_zero_sized_modifier.stmt, storage,
                           compt, align);
    case AST_STMT_VAR_DECL:
        return handle_var_decl(fid, lctx, block, stmt, storage, compt, align);
    case AST_STMT_VAR_INIT_DECL:
        return handle_var_init_decl(fid, lctx, block, stmt, storage, compt, align);
    case AST_STMT_DEFTYPE:
        return handle_deftype(fid, lctx, stmt);
    case AST_STMT_BLOCK:
        return handle_block(fid, lctx, block, stmt);
    case AST_STMT_EXPR:
        return handle_expr_stmt(fid, lctx, block, stmt);
    case AST_STMT_EMPTY:
        return {};
    case AST_STMT_BREAK:
        return handle_break(fid, lctx, block, stmt);
    case AST_STMT_CONTINUE:
        return handle_continue(fid, lctx, block, stmt);
    case AST_STMT_IF:
        return handle_if(fid, lctx, block, stmt);
    case AST_STMT_WHILE:
        return handle_while(fid, lctx, block, stmt);
    case AST_STMT_FOR:
        return handle_for(fid, lctx, block, stmt);
    case AST_STMT_YIELD:
        return handle_yield(fid, lctx, block, stmt);
    case AST_STMT_FOR_IN:
        return handle_for_in(fid, lctx, block, stmt);

        // poisoned/malformed:
    case AST_STMT_ELSE:
    case AST_STMT_VISIBILITY_MODIFIER:
    case AST_STMT_STRUCT_DEF:
    case AST_STMT_CONTRACT_DEF:
    case AST_STMT_CONTRACT_IMPL:
    case AST_STMT_UNION_DEF:
    case AST_STMT_VARIANT_DEF:
    case AST_STMT_VARIANT_FIELD_DECL:
    case AST_STMT_FN_DECL:
    case AST_STMT_EXTERN_BLOCK:
    case AST_STMT_EXPORT_BLOCK:
    case AST_STMT_FILE:
    case AST_STMT_MODULE:
    case AST_STMT_FN_PROTOTYPE:
    case AST_STMT_IMPORT:
    case AST_STMT_INVALID:
        break;
    }
    return {};
}

OptId<ExecId> RuntimeSolver::handle_compt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                          const ast_stmt_t* stmt, uint8_t align) {
    assert(stmt->type == AST_STMT_COMPT_MODIFIER);
    // just check for this since duplicate compt is already handled
    return handle_stmt(fid, lctx, block, stmt->stmt.compt_modifier.stmt, storage::statik,
                       compt::compt, align);
}

OptId<ExecId> RuntimeSolver::handle_static(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                           const ast_stmt_t* stmt, storage storage, compt compt,
                                           uint8_t align) {
    assert(stmt->type == AST_STMT_STATIC_MODIFIER);
    if (storage == storage::statik) {
        Span span{context, fid, stmt->first};

        DiagLinker dl{context};

        dl.link(context.emplace_diagnostic(span, diag_code::redundant_static_qualifier,
                                           diag_type::warning));

        if (compt == compt::compt) {
            dl.link(context.emplace_diagnostic(span, diag_code::compt_vars_are_implicitly_static,
                                               diag_type::note, DiagnosticInfoNoPreview{}));
        }

        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::remove, diag_type::help,
            DiagnosticSymbolAfterMessage{.sid = context.symbol_id<"static">()}));
    }
    return handle_stmt(fid, lctx, block, stmt->stmt.compt_modifier.stmt, storage::statik, compt,
                       align);
}

OptId<ExecId> RuntimeSolver::handle_alignas(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                            const ast_stmt_t* stmt, storage storage, compt compt,
                                            uint8_t align) {
    assert(stmt->type == AST_STMT_ALIGNAS_MODIFIER);

    DiagLinker dl{context};

    Span span{context, fid, stmt->first};

    if (compt == compt::compt) {
        dl.link(context.emplace_diagnostic(span, diag_code::aligning_a_compt_variable_does_nothing,
                                           diag_type::warning));
    }
    if (align) {
        dl.link(context.emplace_diagnostic(span, diag_code::multiple_alignas_on_one_def,
                                           diag_type::error));
    }

    OptId<ExecId> maybe_align_eid = ComptExprSolver{def_visitor}.solve_builtin_compt_expr(
        fid, lctx.scope, stmt->stmt.alignaz.align_expr, builtin_type::u8);

    // just do this without aligning in order to minimize cascading errors
    const auto fail_align
        = [this, fid, lctx, &block, stmt, storage, compt, align] [[nodiscard]] () {
              return handle_stmt(fid, lctx, block, stmt->stmt.alignaz.inner, storage, compt, align);
          };

    if (maybe_align_eid.empty()) {
        return fail_align();
    }

    const Exec& exec = context.exec(maybe_align_eid.as_id());

    if (!exec.holds<ExecConst>()) {
        return fail_align();
    }

    if (exec.as<ExecConst>().holds<u8>()) {
        const auto val = exec.as<ExecConst>().as<u8>();
        if (!std::has_single_bit(val)) {
            dl.link(context.emplace_diagnostic(
                exec.span, diag_code::alignas_value_should_be_a_power_of_2, diag_type::error));
            return fail_align();
        }
        return handle_stmt(fid, lctx, block, stmt->stmt.alignaz.inner, storage, compt, val);
    }
    return fail_align();
}

OptId<ExecId> RuntimeSolver::handle_var_decl(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                             const ast_stmt_t* stmt, storage storage, compt compt,
                                             uint8_t align) {
    assert(stmt->type == AST_STMT_VAR_DECL);
    const SymbolId name = context.symbol_id(stmt->stmt.var_decl.name);
    const Span span{context, fid, stmt};

    OptId<TypeId> maybe_tid = TypeResolver{context, def_visitor}.resolve_type(
        fid, lctx.scope, stmt->stmt.var_decl.type);

    if (maybe_tid.empty()) {
        return {};
    }

    if (TypeTransformer<TypeContainsVar>{context}(maybe_tid.as_id())) {
        context.emplace_diagnostic_with_message_value(
            context.type(maybe_tid.as_id()).span,
            diag_code::should_have_explicit_type_since_it_has_no_initializer, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = name});
    }

    OptTombId<ExecId> maybe_compt_eid{};
    OptId<ExecId> maybe_runtime_eid{};

    if (compt == compt::compt || storage == storage::statik) {
        maybe_compt_eid = OptTombId<ExecId>::or_tomb(
            context.try_default_value_for_type(maybe_tid.as_id(), span, /*compt=*/true));
    } else {
        maybe_runtime_eid
            = context.try_default_value_for_type(maybe_tid.as_id(), span, /*compt=*/false);
    }

    const DefId did = context.register_def(name, compt == compt::compt, storage == storage::statik,
                                           align, span, stmt,
                                           DefVariable{
                                               .type_id = maybe_tid.as_id(),
                                               .compt_value = maybe_compt_eid,
                                           },
                                           {});

    // record in scope
    context.insert_variable(lctx.scope, name, did);
    context.report_if_compt_needs_drop(did, context.def(did).as<DefVariable>().type_id);

    // always emplace the did
    push_local(block, did);

    if (storage != storage::statik) {
        locals.push_back(did);
    }

    if (maybe_runtime_eid.has_value()) {
        block.push_back_exec(emplace_init(
            did,
            context.emplace_exec(ExecVariable{.def_id = did, .type_id = maybe_tid.as_id()}, span),
            maybe_runtime_eid.as_id(), span));
    }

    return maybe_runtime_eid;
}

OptId<ExecId> RuntimeSolver::handle_var_init_decl(FileId fid, LexicalCtx lctx,
                                                  InProgressBlock& block, const ast_stmt_t* stmt,
                                                  storage storage, compt compt, uint8_t align) {
    assert(stmt->type == AST_STMT_VAR_INIT_DECL);

    const SymbolId name = context.symbol_id(stmt->stmt.var_init_decl.name);
    const Span span{context, fid, stmt};

    OptId<TypeId> maybe_written_tid = TypeResolver{context, def_visitor}.resolve_type(
        fid, lctx.scope, stmt->stmt.var_init_decl.type);

    if (maybe_written_tid.empty()) {
        return {};
    }

    if (storage == storage::statik && compt != compt::compt) {
        maybe_written_tid
            = context.var_type_for_init(maybe_written_tid.as_id(), stmt->stmt.var_init_decl.rhs);
    }

    bool var_binds_ref = false;
    TypeId fall_back_tid_which_may_contain_var = maybe_written_tid.as_id();
    const size_t temps_depth = stmt_temps.size();

    OptTombId<ExecId> maybe_compt_eid{};
    OptId<ExecId> maybe_runtime_eid{};

    if (compt == compt::compt || storage == storage::statik) {
        maybe_compt_eid = OptTombId<ExecId>::or_tomb(ComptExprSolver{def_visitor}.solve_expr(
            fid, lctx.scope, stmt->stmt.var_init_decl.rhs, maybe_written_tid));
        if (TypeTransformer<TypeContainsVar>{context}(maybe_written_tid.as_id())
            && maybe_compt_eid.has_value()) {
            const Type written_ty = context.type(maybe_written_tid.as_id());
            maybe_written_tid = infer_type_from_exec(maybe_compt_eid.as_id());
            if (compt != compt::compt && written_ty.holds<TypeRef>()
                && maybe_written_tid.has_value()) {
                maybe_written_tid
                    = context.emplace_ref(maybe_written_tid.as_id(), false, written_ty.span);
            }
        }
    } else {
        maybe_runtime_eid = solve_expr(fid, lctx, stmt->stmt.var_init_decl.rhs, maybe_written_tid);
        if (TypeTransformer<TypeContainsVar>{context}(maybe_written_tid.as_id())
            && maybe_runtime_eid.has_value()) {
            const auto maybe_inferred_tid = infer_type_from_exec(maybe_runtime_eid.as_id());
            if (maybe_inferred_tid.has_value()
                && context.var_binds_ref(maybe_written_tid.as_id(), maybe_inferred_tid.as_id())) {
                var_binds_ref = true;
                maybe_written_tid = maybe_inferred_tid;
            } else if (maybe_inferred_tid.has_value()) {
                // this handles diagnostics, but continue onward regardless as to reduce cascades
                context.guard_non_assignable_inferred_type(
                    maybe_inferred_tid.as_id(), maybe_written_tid.as_id(),
                    context.exec(maybe_runtime_eid.as_id()).span);
                maybe_written_tid = context.with_written_mut(maybe_inferred_tid.as_id(),
                                                             maybe_written_tid.as_id());
            }
        }
    }

    const DefId did = context.register_def(
        name, compt == compt::compt, storage == storage::statik, align, span, stmt,
        DefVariable{
            .type_id
            = maybe_written_tid ? maybe_written_tid.as_id() : fall_back_tid_which_may_contain_var,
            .compt_value = maybe_compt_eid,
            .allow_needless_mut = var_binds_ref,
        },
        {});

    // record in scope
    context.insert_variable(lctx.scope, name, did);
    context.report_if_compt_needs_drop(did, context.def(did).as<DefVariable>().type_id);

    if (maybe_runtime_eid && context.exec(maybe_runtime_eid.as_id()).holds<ExecBorrow>()) {
        ExecId place = context.exec(maybe_runtime_eid.as_id()).as<ExecBorrow>().borrowee;
        while (const auto maybe_access = context.exec(place).try_as<ExecMemberAccess>()) {
            place = maybe_access.value().owner;
        }
        if (const auto init = context.exec(place).try_as<ExecAssignment>()) {
            if (const auto tmp = context.exec(init.value().lhs).try_as<ExecVariable>()) {
                if (auto* const it
                    = std::find(stmt_temps.begin() + static_cast<ptrdiff_t>(temps_depth),
                                stmt_temps.end(), tmp.value().def_id);
                    it != stmt_temps.end()) {
                    stmt_temps.erase(it);
                    block.defs.push_back(tmp.value().def_id);
                }
            }
        }
    }

    // always emplace the did
    push_local(block, did);

    if (storage != storage::statik) {
        locals.push_back(did);
    }

    if (maybe_runtime_eid.has_value()) {
        block.push_back_exec(emplace_init(
            did,
            context.emplace_exec(ExecVariable{.def_id = did, .type_id = maybe_written_tid.as_id()},
                                 span),
            maybe_runtime_eid.as_id(), span));
    }

    return {};
}

OptId<ExecId> RuntimeSolver::handle_deftype(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_DEFTYPE);
    if (stmt->stmt.deftype.aliased_type_expr->type != AST_EXPR_TYPE) {
        return {}; // posioned
    }
    OptId<TypeId> maybe_tid = TypeResolver{context, def_visitor}.resolve_type(
        fid, lctx.scope, stmt->stmt.deftype.aliased_type_expr->expr.type_expr.type);
    if (!maybe_tid.has_value()) {
        return {}; // posioned
    }

    if (const Type& ty = context.type(maybe_tid.as_id()); ty.mut) {
        context.report_deftype_to_mut_type(maybe_tid.as_id());
    }

    SymbolId name = context.symbol_id(stmt->stmt.deftype.alias_id);

    const DefId did
        = context.register_def(name, /*compt=*/false, /*statik=*/false, 0, Span{context, fid, stmt},
                               stmt, DefDeftype{.type = maybe_tid.as_id()}, {});

    // shadowing is fine for local deftypes

    context.insert_type(lctx.scope, name, did);

    return {};
}

OptId<ExecId> RuntimeSolver::handle_block(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                          const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_BLOCK);
    const auto maybe_eid = solve_block(fid, lctx, stmt);
    if (maybe_eid.has_value()) {
        block.push_back_exec(maybe_eid.as_id());
    }
    return maybe_eid;
}

static const ast_expr_t* get_canon_expr(const ast_expr_t* expr) {
    while (expr->type == AST_EXPR_GROUPING) {
        expr = expr->expr.grouping.expr;
    }
    return expr;
}

OptId<ExecId> RuntimeSolver::handle_expr_stmt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                              const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_EXPR);
    auto maybe_eid = handle_any_typed_expr(fid, lctx, stmt->stmt.stmt_expr.expr);
    if (maybe_eid.empty()) {
        return {};
    }
    if (const Exec& exec = context.exec(maybe_eid.as_id());
        exec.holds<ExecDeref>() && !exec.as<ExecDeref>().read) {
        const ExecId inner = exec.as<ExecDeref>().dereferenced;
        if (context.exec(inner).holds<ExecFnCall>()) {
            const auto inner_tid = infer_type_from_exec(inner);
            if (inner_tid && context.type(inner_tid.as_id()).holds<TypeRef>()) {
                maybe_eid = inner;
            }
        }
    }
    if (!context.exec(maybe_eid.as_id()).holds<ExecAssignment>()) {
        maybe_eid = consume(lctx, maybe_eid.as_id());
        if (maybe_eid.empty()) {
            return {};
        }
    }
    const auto maybe_result_tid = infer_type_from_exec(maybe_eid.as_id());
    const bool discards_owned
        = maybe_result_tid && !context.type_is_copyable(maybe_result_tid.as_id());
    DiagLinker dl{context};
    // guard unused expr result
    const ast_expr_type_e expr_type = get_canon_expr(stmt->stmt.stmt_expr.expr)->type;
    if (expr_type != AST_EXPR_ASSERT && expr_type != AST_EXPR_STATIC_ASSERT
        && expr_type != AST_EXPR_FORGET && !exec_result_is_used(context, maybe_eid.as_id())) {
        dl.link(context.emplace_diagnostic(
            context.exec(maybe_eid.as_id()).span, diag_code::result_of_expression_is_unused,
            diag_type::warning,
            DiagnosticSubCode{.sub_code = diag_code::expression_has_no_side_effects}));
    }
    // guard wrongly discarded values
    if (const Exec& exec = context.exec(maybe_eid.as_id()); exec.holds<ExecFnCall>()) {
        if (OptId<DefId> maybe_did = context.try_def_for_exec(exec.as<ExecFnCall>().callee)) {

            const Def& def = context.def(maybe_did.as_id());

            if ((def.holds<DefFunction>() && !def.as<DefFunction>().discardable
                 && def.as<DefFunction>().return_type)
                || (def.holds<DefFunctionPrototype>() && def.as<DefFunctionPrototype>().return_type
                    && !def.as<DefFunctionPrototype>().discardable)) {

                dl.link(context.emplace_diagnostic_with_message_value(
                    exec.span, diag_code::ignoring_return_value_of_non_discardable_function,
                    diag_type::error, DiagnosticSymbolAfterMessage{.sid = def.name}));
                dl.link(context.emplace_diagnostic_with_message_value(
                    context.function_header_span_for_def(maybe_did.as_id()),
                    diag_code::declared_here_as_non_discardable, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = def.name}));
            }
        }
    }
    if (discards_owned) {
        maybe_eid = materialize(maybe_eid.as_id(), false);
        if (maybe_eid.empty()) {
            return {};
        }
    }
    block.push_back_exec(maybe_eid.as_id());
    return maybe_eid;
}

OptId<ExecId> RuntimeSolver::handle_break(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                          const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_BREAK);
    if (inside_loop_header) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::break_statement_inside_of_loop_header,
                                   diag_type::error);
        return {};
    }
    if (inside_compt_for) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::break_statement_inside_of_compt_for,
                                   diag_type::error);
        return {};
    }
    if (current_loop_block_eid.empty()) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::break_statement_outside_of_loop, diag_type::error);
        return {};
    }
    current_loop_has_break = true;
    current_loop_exit_maps->push_back(
        snapshot_moves(context, lctx.map, current_loop_base_map.as_id()));
    const auto _ = push_exit_drops(block, lctx, loop_drop_depth, {}, Span{context, fid, stmt});
    const auto eid = context.emplace_exec(
        ExecJump{.block = current_loop_block_eid.as_id(), .spot = jump_spot::end},
        Span{context, fid, stmt});
    block.push_back_exec(eid);
    return eid;
}

OptId<ExecId> RuntimeSolver::handle_continue(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                             const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_CONTINUE);
    if (inside_loop_header) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::continue_statement_inside_of_loop_header,
                                   diag_type::error);
        return {};
    }
    if (inside_compt_for) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::continue_statement_inside_of_compt_for,
                                   diag_type::error);
        return {};
    }
    if (current_loop_block_eid.empty()) {
        context.emplace_diagnostic(Span{context, fid, stmt},
                                   diag_code::continue_statement_outside_of_loop, diag_type::error);
        return {};
    }
    const MoveMapId snapshot = snapshot_moves(context, lctx.map, current_loop_base_map.as_id());
    current_loop_exit_maps->push_back(snapshot);
    current_loop_back_edge_maps->push_back(snapshot);
    const auto _ = push_exit_drops(block, lctx, loop_drop_depth, {}, Span{context, fid, stmt});
    const auto eid = context.emplace_exec(
        ExecJump{.block = current_loop_block_eid.as_id(), .spot = jump_spot::start},
        Span{context, fid, stmt});

    block.push_back_exec(eid);
    return eid;
}

OptId<ExecId> RuntimeSolver::handle_yield(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                          const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_YIELD);
    assert(current_match);
    const auto maybe_value_eid
        = solve_expr(fid, lctx, stmt->stmt.yield_stmt.expr, current_match->result_tid);
    if (maybe_value_eid.empty()) {
        current_match->poisoned = true;
    } else if (current_match->result_tid.empty()) {
        current_match->result_tid = infer_type_from_exec(maybe_value_eid.as_id());
    }
    current_match->exit_maps.push_back(snapshot_moves(context, lctx.map, current_match->base_map));
    const auto eid = context.emplace_exec(
        ExecYield{.yield_value = push_exit_drops(block, lctx, current_match->drop_depth,
                                                 maybe_value_eid, Span{context, fid, stmt})},
        Span{context, fid, stmt});
    block.push_back_exec(eid);
    return eid;
}

OptId<ExecId> RuntimeSolver::solve_loop(FileId fid, LexicalCtx lctx, Span span,
                                        const ast_expr_t* cond_expr, const ast_expr_t* update_expr,
                                        const ast_stmt_t* body_stmt) {
    bool cooked = false;
    const bool outer_inside_loop_header = inside_loop_header;
    const LexicalCtx cond_lctx{.scope = lctx.scope,
                               .map = context.make_persistent_move_map(lctx.map)};

    inside_loop_header = true;
    const auto before_solving_cond_diag_cnt = context.diagnostic_count();
    const size_t temps_depth = stmt_temps.size();
    auto maybe_cond_eid
        = solve_expr(fid, cond_lctx, cond_expr, context.type_for_builtin(builtin_type::boolean));
    OptId<ExecId> cond_prelude{};
    if (maybe_cond_eid && stmt_temps.size() > temps_depth) {
        const Span cond_span = context.exec(maybe_cond_eid.as_id()).span;
        InProgressBlock header{};
        push_flag_resets(header, temps_depth, cond_span);
        const TypeId bool_tid = context.type_for_builtin(builtin_type::boolean);
        // TODO: `cond` is declared in the header block but read after it
        const DefId cond_did = emplace_hidden_local(header, context.symbol_id<"cond">(), bool_tid,
                                                    cond_span, maybe_cond_eid);
        finish_stmt_temps(header, cond_lctx, temps_depth, {});
        cond_prelude = emplace_block_exec(header, cond_lctx, cond_span);
        maybe_cond_eid = context.emplace_exec(ExecVariable{.def_id = cond_did, .type_id = bool_tid},
                                              cond_span);
    }
    const auto after_solving_cond_diag_cnt = context.diagnostic_count();
    if (maybe_cond_eid.has_value()) {
        try_warn_suspicious_assignment_in_cond(maybe_cond_eid.as_id());
    }
    cooked |= maybe_cond_eid.empty();
    if (maybe_cond_eid.has_value()) {
        if (const std::optional<bool> maybe_compt_bool_cond
            = try_compt_bool(maybe_cond_eid.as_id());
            maybe_compt_bool_cond.has_value() && !maybe_compt_bool_cond.value()) {
            const bool cond_already_warned
                = after_solving_cond_diag_cnt > before_solving_cond_diag_cnt;
            const auto d = context.emplace_diagnostic(
                context.exec(maybe_cond_eid.as_id()).span,
                diag_code::condition_is_always_false_so_loop_body_never_executes,
                cond_already_warned ? diag_type::note : diag_type::warning,
                cond_already_warned ? DiagnosticInfoValue{DiagnosticInfoNoPreview{}}
                                    : DiagnosticNoOtherInfo{});
            if (cond_already_warned) {
                context.force_link_diagnostic(d);
            }
        }
    }

    inside_loop_header = outer_inside_loop_header;
    const auto maybe_loop_eid = solve_loop_core(fid, cond_lctx, span, maybe_cond_eid, cooked,
                                                update_expr, body_stmt, {}, true, cond_prelude);
    write_back_moves(context, lctx.map, {MoveExit{.map = cond_lctx.map, .body = {}}});
    return maybe_loop_eid;
}

OptId<ExecId> RuntimeSolver::solve_loop_core(FileId fid, LexicalCtx lctx, Span span,
                                             OptId<ExecId> maybe_cond_eid, bool cooked,
                                             const ast_expr_t* update_expr,
                                             const ast_stmt_t* body_stmt, LoopPrelude prelude,
                                             bool cond_reruns_in_lctx_map,
                                             OptId<ExecId> cond_prelude) {
    const MoveMapId iter_base
        = cond_reruns_in_lctx_map ? context.move_map(lctx.map).parent_map().as_id() : lctx.map;
    const bool outer_inside_loop_header = inside_loop_header;
    const bool outer_inside_compt_for = inside_compt_for;

    const ExecId loop_eid = context.reserve_exec(span);

    const OptId<ExecId> outer_loop_block_eid = current_loop_block_eid;
    const bool outer_loop_has_break = current_loop_has_break;
    const OptId<MoveMapId> outer_loop_base_map = current_loop_base_map;
    const HirSize outer_loop_drop_depth = loop_drop_depth;
    loop_drop_depth = static_cast<HirSize>(live_defs.size());
    llvm::SmallVector<MoveMapId>* const outer_loop_exit_maps = current_loop_exit_maps;
    llvm::SmallVector<MoveMapId>* const outer_loop_back_edge_maps = current_loop_back_edge_maps;
    llvm::SmallVector<MoveMapId> loop_exit_maps{};
    llvm::SmallVector<MoveMapId> loop_back_edge_maps{};
    current_loop_block_eid = loop_eid;
    current_loop_has_break = false;
    current_loop_base_map = iter_base;
    current_loop_exit_maps = &loop_exit_maps;
    current_loop_back_edge_maps = &loop_back_edge_maps;
    inside_loop_header = false;
    inside_compt_for = false;

    const Span body_span{context, fid, body_stmt};
    const LexicalCtx body_lctx{.scope = context.make_small_scope(lctx.scope, body_span),
                               .map = context.make_persistent_move_map(lctx.map)};
    InProgressBlock prelude_block{};
    if (prelude) {
        cooked |= !prelude(loop_eid, body_lctx, prelude_block);
    }
    auto maybe_body_eid = solve_block(fid, body_lctx, body_stmt);
    if (maybe_body_eid.has_value() && prelude) {
        prelude_block.push_back_exec(maybe_body_eid.as_id());
        maybe_body_eid = emplace_block_exec(prelude_block, body_lctx, body_span);
    }
    cooked |= maybe_body_eid.empty();
    inside_compt_for = outer_inside_compt_for;

    const bool has_break = current_loop_has_break;
    current_loop_block_eid = outer_loop_block_eid;
    current_loop_has_break = outer_loop_has_break;
    current_loop_base_map = outer_loop_base_map;
    loop_drop_depth = outer_loop_drop_depth;
    current_loop_exit_maps = outer_loop_exit_maps;
    current_loop_back_edge_maps = outer_loop_back_edge_maps;

    OptId<ExecId> maybe_update_eid{};
    const MoveMapId update_map = context.make_persistent_move_map(body_lctx.map);
    if (update_expr) {
        inside_loop_header = true;
        const LexicalCtx update_lctx{.scope = lctx.scope, .map = update_map};
        const size_t temps_depth = stmt_temps.size();
        maybe_update_eid
            = wrap_temps(update_lctx, temps_depth, solve_expr(fid, update_lctx, update_expr));
        cooked |= maybe_update_eid.empty();
    }
    inside_loop_header = outer_inside_loop_header;

    const MoveExit iter_exit{.map = snapshot_moves(context, update_map, iter_base),
                             .body = maybe_body_eid};
    const bool cond_can_fail
        = maybe_cond_eid.empty() || try_compt_bool(maybe_cond_eid.as_id()) != std::optional{true};
    llvm::SmallVector<MoveExit> loop_exits{};
    if (cond_can_fail) {
        loop_exits.push_back(iter_exit);
    }
    for (const MoveMapId exit_map : loop_exit_maps) {
        loop_exits.push_back(MoveExit{.map = exit_map, .body = {}});
    }
    write_back_moves(context, lctx.map, loop_exits, cond_can_fail);

    llvm::SmallVector<MoveExit> back_edges{iter_exit};
    for (const MoveMapId back_edge_map : loop_back_edge_maps) {
        back_edges.push_back(MoveExit{.map = back_edge_map, .body = {}});
    }
    const MoveMapId back_edge_moves = context.make_persistent_move_map(lctx.map);
    write_back_moves(context, back_edge_moves, back_edges);
    context.move_map(back_edge_moves).for_each_local_move([&](DefId did, MoveResult res) {
        if (context.look_up_variable(lctx.scope, context.def(did).name) != did) {
            return;
        }
        for_each_move_eid(context, res, [&](ExecId move_eid) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic(
                context.exec(move_eid).span,
                diag_code::value_declared_outside_of_loop_is_moved_inside_of_loop,
                diag_type::error));
            dl.link(context.emplace_diagnostic_with_message_value(
                context.def(did).span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = context.def(did).name}));
        });
    });

    // warn on infinitely looping for loops
    if (maybe_cond_eid.has_value() && update_expr) {
        if (const std::optional<bool> maybe_compt_bool_cond
            = try_compt_bool(maybe_cond_eid.as_id());
            maybe_compt_bool_cond.has_value() && maybe_compt_bool_cond.value()) {
            context.emplace_diagnostic(
                context.exec(maybe_cond_eid.as_id()).span,
                diag_code::for_loop_never_terminates_since_condition_is_always_true,
                diag_type::warning);
        }
    }

    if (cooked) {
        const ExecId empty_body_eid = context.emplace_exec(
            ExecBlock{context.emplace_block(Block{.execs = {}, .defs = {}, .lctx = lctx})}, span);
        context.set_reserved_exec_value(loop_eid, ExecLoop{.condition = {},
                                                           .body = empty_body_eid,
                                                           .update = {},
                                                           .has_break = has_break});
        return {};
    }

    if (cond_prelude) {
        InProgressBlock exit_block{};
        exit_block.push_back_exec(
            context.emplace_exec(ExecJump{.block = loop_eid, .spot = jump_spot::end}, body_span));
        InProgressBlock body_block{};
        body_block.push_back_exec(cond_prelude.as_id());
        body_block.push_back_exec(context.emplace_exec(
            ExecBranch{.condition = maybe_cond_eid.as_id(),
                       .then_block = maybe_body_eid.as_id(),
                       .else_block = emplace_block_exec(exit_block, lctx, body_span)},
            body_span));
        context.set_reserved_exec_value(
            loop_eid, ExecLoop{.condition = {},
                               .body = emplace_block_exec(body_block, lctx, body_span),
                               .update = maybe_update_eid,
                               .has_break = true});
        return loop_eid;
    }
    context.set_reserved_exec_value(loop_eid, ExecLoop{.condition = maybe_cond_eid.as_id(),
                                                       .body = maybe_body_eid.as_id(),
                                                       .update = maybe_update_eid,
                                                       .has_break = has_break});
    return loop_eid;
}

OptId<ExecId> RuntimeSolver::handle_while(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                          const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_WHILE);
    const ast_stmt_while_t while_stmt = stmt->stmt.while_stmt;
    const auto maybe_loop_eid = solve_loop(fid, lctx, Span{context, fid, stmt},
                                           while_stmt.condition, nullptr, while_stmt.body_stmt);
    if (maybe_loop_eid.has_value()) {
        block.push_back_exec(maybe_loop_eid.as_id());
    }
    return maybe_loop_eid;
}

OptId<ExecId> RuntimeSolver::handle_for(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                        const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_FOR);
    const ast_stmt_for_t for_stmt = stmt->stmt.for_stmt;
    const Span span{context, fid, stmt};

    const LexicalCtx for_lctx{.scope = context.make_small_scope(lctx.scope, span), .map = lctx.map};
    InProgressBlock for_block{};
    handle_stmt(fid, for_lctx, for_block, for_stmt.init);

    const auto maybe_loop_eid
        = solve_loop(fid, for_lctx, span, for_stmt.condition, for_stmt.step, for_stmt.body_stmt);
    if (maybe_loop_eid.empty()) {
        return {};
    }
    for_block.push_back_exec(maybe_loop_eid.as_id());

    block.push_back_exec(emplace_block_exec(for_block, for_lctx, span));
    return maybe_loop_eid;
}

std::optional<bool> RuntimeSolver::try_compt_bool(ExecId eid) {

    const auto maybe_cond = context.exec(eid).try_as<ExecConst>();
    if (!maybe_cond.has_value()) {
        return std::nullopt;
    }
    return maybe_cond.value().try_as<bool>();
}

std::optional<bool> RuntimeSolver::solve_compt_condition(FileId fid, LexicalCtx lctx,
                                                         const ast_expr_t* cond) {
    const auto maybe_cond_eid = ComptExprSolver{def_visitor}.solve_expr(
        fid, lctx.scope, cond, context.type_for_builtin(builtin_type::boolean));
    if (maybe_cond_eid.empty()) {
        return std::nullopt;
    }
    return try_compt_bool(maybe_cond_eid.as_id());
}

OptId<ExecId> RuntimeSolver::handle_if(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                       const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_IF);

    const ast_stmt_if_t if_stmt = stmt->stmt.if_stmt;
    const TypeId bool_tid = context.type_for_builtin(builtin_type::boolean);
    const ast_stmt_t* else_body = if_stmt.has_else && if_stmt.else_stmt->type == AST_STMT_ELSE
                                      ? if_stmt.else_stmt->stmt.else_stmt.body_stmt
                                      : nullptr;
    bool cooked = if_stmt.has_else && !else_body;

    const auto solve_body
        = [this, fid](LexicalCtx body_lctx, const ast_stmt_t* body) -> OptId<ExecId> {
        if (body->type == AST_STMT_BLOCK) {
            return solve_block(fid, body_lctx, body);
        }
        const Span body_span{context, fid, body};
        const LexicalCtx inner_lctx{.scope = context.make_small_scope(body_lctx.scope, body_span),
                                    .map = body_lctx.map};
        InProgressBlock inner{};
        if (handle_stmt(fid, inner_lctx, inner, body).empty() && inner.execs.empty()) {
            return {};
        }
        return emplace_block_exec(inner, inner_lctx, body_span);
    };

    const LexicalCtx then_lctx{
        .scope = context.make_small_scope(lctx.scope, Span{context, fid, if_stmt.body_stmt}),
        .map = context.make_persistent_move_map(lctx.map)};
    InProgressBlock then_prelude{};

    OptId<ExecId> maybe_cond_eid{};
    if (if_stmt.compt) {
        const auto maybe_bool = solve_compt_condition(fid, lctx, if_stmt.condition);

        // never solve the non-taken branch
        if (maybe_bool.has_value() && !cooked) {
            const ast_stmt_t* taken = maybe_bool.value() ? if_stmt.body_stmt : else_body;
            if (!taken) {
                InProgressBlock empty{};
                return emplace_block_exec(empty, lctx, Span{context, fid, stmt});
            }
            const auto maybe_taken_eid = solve_body(lctx, taken);
            if (maybe_taken_eid.has_value()) {
                block.push_back_exec(maybe_taken_eid.as_id());
            }
            return maybe_taken_eid;
        }
        cooked = true;
    } else {
        const auto before_solving_cond_diag_cnt = context.diagnostic_count();
        const ast_expr_t* cond_expr = if_stmt.condition;
        while (cond_expr->type == AST_EXPR_GROUPING) {
            cond_expr = cond_expr->expr.grouping.expr;
        }
        const bool is_decomp
            = cond_expr->type == AST_EXPR_BINARY
              && ComptBinaryOp{cond_expr->expr.binary.op}.holds<is_as_op>()
              && ComptBinaryOp{cond_expr->expr.binary.op}.as<is_as_op>() == is_as_op::is
              && cond_expr->expr.binary.rhs->type == AST_EXPR_VARIANT_DECOMP
              && cond_expr->expr.binary.rhs->expr.variant_decomp.vars.len;
        if (is_decomp) {
            IsDecompTarget decomp_target{.then_lctx = then_lctx, .then_block = then_prelude};
            maybe_cond_eid = handle_is(fid, lctx, cond_expr, &decomp_target);
        } else {
            maybe_cond_eid = solve_expr(fid, lctx, if_stmt.condition, bool_tid);
        }
        const auto after_solving_cond_diag_cnt = context.diagnostic_count();
        if (maybe_cond_eid.has_value()) {
            try_warn_suspicious_assignment_in_cond(maybe_cond_eid.as_id());
        }
        cooked |= maybe_cond_eid.empty();

        // warn cond always true/false
        if (maybe_cond_eid.has_value()) {
            if (const std::optional<bool> maybe_compt_bool_cond
                = try_compt_bool(maybe_cond_eid.as_id());
                maybe_compt_bool_cond.has_value()) {
                const bool cond_is_true = maybe_compt_bool_cond.value();
                const bool cond_already_warned
                    = after_solving_cond_diag_cnt > before_solving_cond_diag_cnt;
                if (get_canon_expr(cond_expr)->type != AST_EXPR_IN_COMPT) {
                    if (!cond_already_warned) {
                        context.emplace_diagnostic_with_message_value(
                            context.exec(maybe_cond_eid.as_id()).span,
                            diag_code::if_condition_always_evaluates_to, diag_type::warning,
                            DiagnosticSymbolAfterMessage{
                                .sid = cond_is_true ? context.symbol_id<"true">()
                                                    : context.symbol_id<"false">()});
                    }
                    context.force_link_diagnostic(context.emplace_diagnostic(
                        Span{context, fid, if_stmt.body_stmt},
                        cond_is_true ? diag_code::if_body_will_always_execute
                                     : diag_code::if_body_will_never_execute,
                        cond_already_warned ? diag_type::note : diag_type::warning));
                    if (!cond_already_warned) {
                        context.force_link_diagnostic(context.emplace_diagnostic(
                            Span{context, fid, stmt->first},
                            diag_code::for_conditional_compilation_use_if_compt, diag_type::help));
                        context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                            Span{context, fid, stmt->first}, diag_code::replace_with,
                            diag_type::help,
                            DiagnosticSymbolAfterMessage{.sid = context.symbol_id<"if compt">()}));
                    }
                }
            }
        }
    }

    OptId<ExecId> maybe_then_eid = solve_body(then_lctx, if_stmt.body_stmt);
    cooked |= maybe_then_eid.empty();
    if (maybe_then_eid.has_value() && !then_prelude.defs.empty()) {
        then_prelude.push_back_exec(maybe_then_eid.as_id());
        maybe_then_eid
            = emplace_block_exec(then_prelude, then_lctx, Span{context, fid, if_stmt.body_stmt});
    }

    OptId<ExecId> maybe_else_eid{};
    if (else_body) {
        const LexicalCtx else_lctx{
            .scope = context.make_small_scope(lctx.scope, Span{context, fid, else_body}),
            .map = context.make_persistent_move_map(lctx.map)};
        maybe_else_eid = solve_body(else_lctx, else_body);
        cooked |= maybe_else_eid.empty();
        write_back_moves(context, lctx.map,
                         {MoveExit{.map = then_lctx.map, .body = maybe_then_eid},
                          MoveExit{.map = else_lctx.map, .body = maybe_else_eid}});
    } else {
        write_back_moves(context, lctx.map,
                         {MoveExit{.map = then_lctx.map, .body = maybe_then_eid}}, true);
    }

    if (cooked) {
        return {};
    }

    const ExecId eid = context.emplace_exec(ExecBranch{.condition = maybe_cond_eid.as_id(),
                                                       .then_block = maybe_then_eid.as_id(),
                                                       .else_block = maybe_else_eid},
                                            Span{context, fid, stmt});
    block.push_back_exec(eid);
    return eid;
}

[[nodiscard]] OptId<ExecId> RuntimeSolver::handle_any_typed_expr(FileId fid, LexicalCtx lctx,
                                                                 const ast_expr_t* expr) {
    switch (expr->type) {
    case AST_EXPR_PACK_ELEM:
        return resolve_pack_elem(lctx, expr);
    case AST_EXPR_PACK_EXPAND:
        context.emplace_diagnostic(Span{context, fid, expr},
                                   diag_code::pack_expansion_is_only_allowed_as_a_function_argument,
                                   diag_type::error);
        return {};
        // ------------------ these are purely compt eval'd ------------------
    case AST_EXPR_COMPT:
    case AST_EXPR_STATIC_ASSERT:
    case AST_EXPR_DEFINED:
    case AST_EXPR_HAS_CONTRACT:
    case AST_EXPR_INFERABLE_AS:
    case AST_EXPR_TYPE_KIND_QUERY:
    case AST_EXPR_DIAGNOSTIC:
    case AST_EXPR_MEMBERS_OF:
    case AST_EXPR_STATICS_OF:
    case AST_EXPR_REFLECTED_ID:
    case AST_EXPR_REFLECTED_SCOPED_ID:
    case AST_EXPR_ALIGNOF:
    case AST_EXPR_SAME_TYPE:
    case AST_EXPR_SIZEOF:
    case AST_EXPR_TYPE_ID:
    case AST_EXPR_TYPE_TO_STR:
    case AST_EXPR_DEBUG:
    case AST_EXPR_VOID:
        return ComptExprSolver{def_visitor}.solve_expr(fid, lctx.scope, expr);
        // ^^^^^^^^^^^^^^^^^^^^^^^ ^^^^^^^^^^^^^^^^^^^^^ ^^^^^^^^^^^^^^^^^^^^^
    case AST_EXPR_IN_COMPT:
        return context.emplace_compt_exec(ExecComptConstant{false}, Span{context, fid, expr});
    case AST_EXPR_LITERAL:
        return handle_literal(fid, expr);
    case AST_EXPR_ID:
        return handle_any_id(fid, lctx, expr);
    case AST_EXPR_GENERIC_ID:
        return handle_any_generic_id(fid, lctx, expr);
    case AST_EXPR_STRUCT_INIT:
        return handle_struct_or_union_init(fid, lctx, expr, {});
    case AST_EXPR_LIST_LITERAL:
        return handle_list_literal(fid, lctx, expr, {});
    case AST_EXPR_ARRAY_INIT:
        return solve_array_init_impl(*this, fid, lctx.scope, lctx.map, expr, {});
    case AST_EXPR_GROUPING:
        return handle_grouping(fid, lctx, expr, {});
    case AST_EXPR_TUPLE_INIT:
        return handle_tuple_init(fid, lctx, expr);
    case AST_EXPR_BORROW:
        return handle_borrow(fid, lctx, expr);
    case AST_EXPR_PRE_UNARY:
        return handle_preunary(fid, lctx, expr);
    case AST_EXPR_POST_UNARY:
        return handle_postunary(fid, lctx, expr);
    case AST_EXPR_ADDR_OF:
        return handle_addr_of(fid, lctx, expr);
    case AST_EXPR_PTR_WRITE:
        return handle_ptr_write(fid, lctx, expr);
    case AST_EXPR_PTR_READ:
        return handle_ptr_read(fid, lctx, expr);
    case AST_EXPR_FORGET:
        return handle_forget(fid, lctx, expr);
    case AST_EXPR_FORWARD:
        return handle_forward(fid, lctx, expr);
    case AST_EXPR_TUDU:
    case AST_EXPR_PANIC:
        return handle_panic(fid, lctx, expr);
    case AST_EXPR_ASSERT:
        return handle_assert(fid, lctx, expr);
    case AST_EXPR_BINARY:
        return handle_binary_expr(fid, lctx, expr);
    case AST_EXPR_SUBSCRIPT:
        return handle_subscript(fid, lctx, expr);
    case AST_EXPR_FN_CALL:
        return handle_fn_call(fid, lctx, expr);
    case AST_EXPR_MATCH:
        return handle_match(fid, lctx, expr, {});
    case AST_EXPR_TERNARY_IF:
        return handle_ternary_if(fid, lctx, expr, {});
    case AST_EXPR_CLOSURE:
        return handle_closure(fid, lctx, expr);
    case AST_EXPR_TRY:
        return handle_try(fid, lctx, expr);
    case AST_EXPR_BLOCK:
        diag_not_yet_implemented(Span{context, fid, expr});
        break;

    // the are malformed to end up here:
    case AST_EXPR_MATCH_BRANCH:
    case AST_EXPR_TYPE:
    case AST_EXPR_ELSE_MATCH_PATTERN:
    case AST_EXPR_STRUCT_MEMBER_INIT:
    case AST_EXPR_VARIANT_DECOMP:
    case AST_EXPR_INVALID:
        break;
    }
    return {};
}

OptId<ExecId> RuntimeSolver::handle_any_id(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                           bool check_moved, OptId<TypeId> maybe_into_tid,
                                           bool keep_compt_variable) {
    assert(expr->type == AST_EXPR_ID);
    const auto maybe_eid = handle_any_id_impl<compt_or_runtime::runtime>(
        context, def_visitor, fid, lctx.scope, expr->expr.id.slice, {}, maybe_into_tid,
        keep_compt_variable);
    if (maybe_eid.empty() || (enclosing && is_capture(maybe_eid.as_id()))) {
        return {};
    }
    if (!check_moved) {
        return maybe_eid;
    }
    const auto maybe_var = context.exec(maybe_eid.as_id()).try_as<ExecVariable>();
    if (!maybe_var.has_value()) {
        return maybe_eid;
    }
    return check_not_moved(maybe_eid.as_id(), lctx.map) ? maybe_eid : OptId<ExecId>{};
}

bool RuntimeSolver::check_not_moved(ExecId var, MoveMapId map) {
    const DefId did = context.exec(var).as<ExecVariable>().def_id;
    const MoveResult res = context.moved(map, did);
    if (res.empty()) {
        for (SkippedOperands& group : skipped) {
            if (group.solving_later_ones) {
                group.uses.push_back(var);
            }
        }
        return true;
    }
    DiagLinker dl{context};
    dl.link(context.emplace_diagnostic_with_message_value(
        context.exec(var).span, diag_code::use_of_moved_value, diag_type::error,
        DiagnosticSymbolAfterMessage{.sid = context.def(did).name}));
    for_each_move_eid(context, res, [&](ExecId move_eid) {
        dl.link(context.emplace_diagnostic(context.exec(move_eid).span, diag_code::value_moved_here,
                                           diag_type::note));
    });
    return false;
}

bool RuntimeSolver::owns(DefId did) const {
    // locals are pushed as they're registered, so they're sorted
    return std::binary_search(locals.begin(), locals.end(), did,
                              [](DefId a, DefId b) { return a.raw() < b.raw(); })
           || llvm::any_of(params,
                           [&](auto param_didx) { return context.def_id(param_didx) == did; });
}

bool RuntimeSolver::is_capture(ExecId eid) {
    const Exec* e = &context.exec(eid);
    if (e->holds<ExecDeref>()) { // refs are auto-dereferenced
        e = &context.exec(e->as<ExecDeref>().dereferenced);
    }
    if (!e->holds<ExecVariable>()) {
        return false;
    }
    const DefId did = e->as<ExecVariable>().def_id;
    const Def& def = context.def(did);
    if (def.compt) {
        return false;
    }
    const RuntimeSolver* owner = enclosing;
    while (owner && !owner->owns(did)) {
        owner = owner->enclosing;
    }
    if (!owner) {
        return false;
    }
    DiagLinker dl{context};
    dl.link(context.emplace_diagnostic(context.exec(eid).span,
                                       diag_code::closures_cannot_capture_runtime_variables_yet,
                                       diag_type::error));
    dl.link(context.emplace_diagnostic_with_message_value(
        def.span, diag_code::declared_here, diag_type::note,
        DiagnosticSymbolBeforeMessage{.sid = def.name}));
    return true;
}

OptId<ExecId> RuntimeSolver::handle_any_generic_id(FileId fid, LexicalCtx lctx,
                                                   const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_GENERIC_ID);

    ComptExprSolver solver{def_visitor};
    const auto maybe_gen_args
        = solver.lower_generic_args(fid, lctx.scope, expr->expr.generic_id.args);
    if (maybe_gen_args.empty()) {
        return {};
    }

    return handle_any_id_impl<compt_or_runtime::runtime>(
        context, def_visitor, fid, lctx.scope, expr->expr.generic_id.slice, maybe_gen_args.as_id());
}

OptId<ExecId> RuntimeSolver::handle_literal(FileId fid, const ast_expr_t* expr) {
    const auto maybe_value = solve_expr_literal(context, fid, expr);
    if (!maybe_value) {
        return {};
    }
    return context.emplace_compt_exec(maybe_value.value(), Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_literal(FileId fid, const ast_expr_t* expr, TypeId into_tid) {
    const auto maybe_value = solve_expr_literal(context, fid, expr);
    if (!maybe_value) {
        return {};
    }
    const Type& ty = context.type(into_tid);
    if (!ty.holds<TypeBuiltin>()) {
        return context.emplace_compt_exec(maybe_value.value(), Span{context, fid, expr});
    }
    const auto bin_type = ty.as<TypeBuiltin>().type;
    const auto maybe_converted = maybe_value.value().try_down_convert_to(bin_type);
    // take converted if successful, else take the original value
    return context.emplace_compt_exec(
        maybe_converted ? maybe_converted.value() : maybe_value.value(), Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_struct_or_union_init(FileId fid, LexicalCtx lctx,
                                                         const ast_expr_t* expr,
                                                         OptId<TypeId> maybe_into_tid) {
    return handle_struct_or_union_init_impl(*this, fid, lctx.scope, lctx.map, expr, maybe_into_tid);
}

OptId<ExecId> RuntimeSolver::handle_list_literal(FileId fid, LexicalCtx lctx,
                                                 const ast_expr_t* expr,
                                                 OptId<TypeId> maybe_into_tid) {
    return solve_list_literal_impl(*this, fid, lctx.scope, lctx.map, expr, maybe_into_tid);
}

OptId<ExecId> RuntimeSolver::handle_tuple_init(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                               OptId<TypeId> maybe_into_tid) {
    return solve_tuple_init_impl(*this, fid, lctx.scope, lctx.map, expr, maybe_into_tid);
}

OptId<ExecId> RuntimeSolver::handle_fn_call(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                            OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_FN_CALL);
    return solve_fn_call_impl(*this, fid, lctx.scope, lctx.map, expr, std::nullopt, maybe_into_tid);
}

[[nodiscard]] static bool is_builtin(const Type& ty, builtin_type bt) {
    return ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == bt;
}

void RuntimeSolver::link_return_type_note(DiagLinker& dl) {
    if (return_tid.has_value()) {
        dl.link(context.emplace_diagnostic_with_message_value(
            context.type(return_tid.as_id()).span, diag_code::function_has_return_type,
            diag_type::note, DiagnosticTypeAfterMessage{.tid = return_tid.as_id()}));
    }
}

ExecId RuntimeSolver::emplace_discriminant(DefId variant_did, DefId field_did, Span span) {
    const auto discrim_type = context.def(variant_did).as<DefVariant>().type_of_discriminant();
    return context.emplace_compt_exec(
        ExecConst{context.def(field_did).member_idx}.try_down_convert_to(discrim_type).value(),
        span);
}

RuntimeSolver::payload_use RuntimeSolver::payload_use_of(const ast_expr_t* pattern,
                                                         DefId field_did) const {
    if (pattern->type != AST_EXPR_VARIANT_DECOMP || !pattern->expr.variant_decomp.vars.len) {
        return payload_use::none;
    }
    const auto field = context.def(field_did).try_as<DefVariantField>();
    if (!field) {
        return payload_use::move;
    }
    const ast_slice_of_params_t vars = pattern->expr.variant_decomp.vars;
    payload_use use = payload_use::borrow;
    for (size_t i = 0; i < vars.len && i < field->members.len(); ++i) {
        const ast_param_t* var = vars.start[i];
        if (!var->valid) {
            continue;
        }
        if (var->type->tag == AST_TYPE_REF_PTR
            && var->type->type.ptr_ref.modifier->type == TOK_AMPER) {
            if (var->type->type.ptr_ref.mut) {
                use = std::max(use, payload_use::borrow_mut);
            }
        } else if (const DefId member_did = context.def_id(field->members.get(i));
                   !context.type_is_copyable(context.def(member_did).as<DefVariable>().type_id)) {
            use = payload_use::move;
        }
    }
    return use;
}

std::optional<RuntimeSolver::Scrutinee> RuntimeSolver::hold_scrutinee(LexicalCtx lctx, ExecId eid,
                                                                      payload_use use, Span span) {
    const Exec& exec = context.exec(eid);
    const bool plain_variable
        = exec.holds<ExecVariable>()
          || (exec.holds<ExecDeref>()
              && context.exec(exec.as<ExecDeref>().dereferenced).holds<ExecVariable>());
    Scrutinee res{.value = eid, .place = eid, .tmp = {}};
    if (use != payload_use::none && !plain_variable) {
        // the place is only evaluated once, even though its discriminant and payload are both read
        const auto maybe_tid = infer_type_from_exec(eid);
        if (maybe_tid.empty()) {
            return std::nullopt;
        }
        const bool by_ref = use != payload_use::move && !exec.compt && context.is_lvalue(eid)
                            && !context.type(maybe_tid.as_id()).holds<TypeRef>();
        const bool mut = use == payload_use::borrow_mut;
        const auto maybe_held_eid
            = by_ref ? try_checked_borrow(context, mut ? context.mark_as_mutated(eid) : eid, mut,
                                          exec.span)
                     : consume(lctx, eid);
        if (maybe_held_eid.empty()) {
            return std::nullopt;
        }
        const auto maybe_tmp_eid = materialize(maybe_held_eid.as_id(), false, true);
        if (maybe_tmp_eid.empty()) {
            return std::nullopt;
        }
        res.value = maybe_tmp_eid.as_id();
        res.place = context.exec(res.value).as<ExecAssignment>().lhs;
        res.tmp = context.exec(res.place).as<ExecVariable>().def_id;
    } else if (use == payload_use::none) {
        // a temporary that's only tested still needs to be dropped
        const auto maybe_tid = infer_type_from_exec(eid);
        if (maybe_tid.empty()) {
            return std::nullopt;
        }
        if (!context.type_is_copyable(maybe_tid.as_id())) {
            const auto maybe_tmp_eid = materialize(eid, false);
            if (maybe_tmp_eid.empty()) {
                return std::nullopt;
            }
            res.value = maybe_tmp_eid.as_id();
        }
    }
    // match what a reference refers to, e.g. for `match (&v)`
    res.value = auto_deref_ref(context, res.value, span);
    res.place = auto_deref_ref(context, res.place, span);
    return res;
}

OptId<ExecId> RuntimeSolver::handle_match(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                          OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_MATCH);

    const auto maybe_scrutinee_eid = solve_place(fid, lctx, expr->expr.match_expr.matched);
    if (maybe_scrutinee_eid.empty()) {
        return {};
    }
    ExecId scrutinee_eid = maybe_scrutinee_eid.as_id();
    const auto maybe_scrutinee_tid = infer_type_from_exec(scrutinee_eid);
    if (maybe_scrutinee_tid.empty()) {
        return {};
    }
    const TypeId scrutinee_tid = maybe_scrutinee_tid.as_id();
    const ast_slice_of_exprs_t branches = expr->expr.match_expr.branches;
    const Span span{context, fid, expr};

    ComptExprSolver compt_solver{def_visitor};
    OptId<DefId> maybe_variant_did{};
    if (const Type& ty = context.type(context.try_decay(scrutinee_tid)); ty.holds<TypeVariant>()) {
        maybe_variant_did = def_visitor.visit_as_independent(ty.as<TypeVariant>().def_id);
        if (!context.def(maybe_variant_did.as_id()).holds<DefVariant>()) {
            return {};
        }
    }

    if (maybe_variant_did.has_value()) {
        if (!valid_exhaustive_match_for_variant(
                *this, lctx.scope, context.def(maybe_variant_did.as_id()).as<DefVariant>().scope,
                fid, maybe_variant_did.as_id(), expr)) {
            return {};
        }
    } else if (!valid_exhaustive_match_for_non_variant(compt_solver, lctx.scope, fid, expr,
                                                       scrutinee_eid)) {
        return {};
    }

    const auto field_for_pattern = [&](const ast_expr_t* pattern) -> OptId<DefId> {
        const token_ptr_slice_t id_slice = pattern->type == AST_EXPR_ID
                                               ? pattern->expr.id.slice
                                               : pattern->expr.variant_decomp.id;
        const auto sid_slice = context.symbol_slice(id_slice);
        const Span pattern_span{context, fid, pattern};
        const ScopeId variant_scope = context.def(maybe_variant_did.as_id()).as<DefVariant>().scope;
        for (const ScopeId scope : {variant_scope, lctx.scope}) {
            if (const auto maybe_did
                = context.look_up_scoped_type(scope, sid_slice, pattern_span, &def_visitor)) {
                return maybe_did;
            }
        }
        return context.look_up_scoped_variable(lctx.scope, sid_slice, pattern_span);
    };

    const auto decomposes = +[](const ast_expr_t* pattern) {
        return pattern->type == AST_EXPR_VARIANT_DECOMP && pattern->expr.variant_decomp.vars.len;
    };

    auto use = payload_use::none;
    for (size_t i = 0; i < branches.len; ++i) {
        const ast_expr_match_branch_t branch = branches.start[i]->expr.match_branch;
        if (check_for_multi_decomps_on_match_branch(context, fid, branch)) {
            return {};
        }
        for (size_t k = 0; k < branch.patterns.len; ++k) {
            const ast_expr_t* pattern = branch.patterns.start[k];
            if (!decomposes(pattern)) {
                continue;
            }
            const auto maybe_field_did
                = maybe_variant_did.has_value() ? field_for_pattern(pattern) : OptId<DefId>{};
            use = std::max(use, maybe_field_did.has_value()
                                    ? payload_use_of(pattern, maybe_field_did.as_id())
                                    : payload_use::move);
        }
    }

    const auto maybe_scrutinee = hold_scrutinee(lctx, scrutinee_eid, use, span);
    if (!maybe_scrutinee) {
        return {};
    }
    scrutinee_eid = maybe_scrutinee->value;
    const ExecId scrutinee_ref_eid = maybe_scrutinee->place;
    const OptId<DefId> maybe_tmp_did = maybe_scrutinee->tmp;

    const TypeId pattern_tid = context.try_decay(scrutinee_tid);
    const auto convert_value = [this, pattern_tid](ExecId eid) {
        const auto maybe_converted = context.try_convert_to(eid, pattern_tid);
        return maybe_converted.has_value() ? maybe_converted.as_id() : eid;
    };
    const auto convert_pattern = [&](ExecId eid) {
        if (!context.exec(eid).holds<ExecRange>()) {
            return convert_value(eid);
        }
        const ExecRange range = context.exec(eid).as<ExecRange>();
        const Span range_span = context.exec(eid).span;
        return context.emplace_compt_exec(ExecRange{.start = convert_value(range.start),
                                                    .end = convert_value(range.end),
                                                    .inclusive = range.inclusive},
                                          range_span);
    };

    MatchCtx match_ctx{.result_tid = maybe_into_tid,
                       .base_map = lctx.map,
                       .drop_depth = static_cast<HirSize>(live_defs.size()),
                       .exit_maps = {},
                       .poisoned = false};
    MatchCtx* const outer_match = current_match;
    bool poisoned = false;
    llvm::SmallVector<ExecId> branch_eids{};

    for (size_t i = 0; i < branches.len; ++i) {
        const ast_expr_t* branch_expr = branches.start[i];
        const ast_expr_match_branch_t branch = branch_expr->expr.match_branch;
        const Span branch_span{context, fid, branch_expr};
        const LexicalCtx branch_lctx{.scope = context.make_small_scope(lctx.scope, branch_span),
                                     .map = context.make_persistent_move_map(lctx.map)};
        InProgressBlock block{};
        llvm::SmallVector<ExecId> pattern_eids{};

        for (size_t k = 0; k < branch.patterns.len; ++k) {
            const ast_expr_t* pattern = branch.patterns.start[k];
            if (pattern->type == AST_EXPR_ELSE_MATCH_PATTERN) {
                continue;
            }
            if (maybe_variant_did.empty()) {
                const auto maybe_pattern_eid = compt_solver.solve_expr(fid, lctx.scope, pattern);
                if (maybe_pattern_eid.empty()) {
                    return {};
                }
                pattern_eids.push_back(convert_pattern(maybe_pattern_eid.as_id()));
                continue;
            }
            const auto maybe_field_did = field_for_pattern(pattern);
            if (maybe_field_did.empty()) {
                return {};
            }
            const DefId field_did = maybe_field_did.as_id();
            pattern_eids.push_back(emplace_discriminant(maybe_variant_did.as_id(), field_did,
                                                        Span{context, fid, pattern}));
            if (decomposes(pattern)
                && !decompose_variant(fid, branch_lctx, block, pattern, field_did,
                                      scrutinee_ref_eid)) {
                poisoned = true;
            }
        }

        current_match = &match_ctx;
        OptId<ExecId> maybe_value_eid{};
        bool terminated = false;
        if (branch.value->type == AST_EXPR_BLOCK) {
            const ast_slice_of_stmts_t stmts = branch.value->expr.block.stmts;
            for (size_t k = 0; k < stmts.len && !terminated; ++k) {
                const ast_stmt_t* stmt = stmts.start[k];
                const auto maybe_eid = handle_stmt(fid, branch_lctx, block, stmt);
                terminated
                    = stmt->type == AST_STMT_BREAK || stmt->type == AST_STMT_CONTINUE
                      || stmt->type == AST_STMT_YIELD
                      || (maybe_eid.has_value() && definitely_diverges(context, maybe_eid.as_id()));
                if (terminated && k + 1 < stmts.len) {
                    DiagLinker dl{context};
                    dl.link(context.emplace_diagnostic(
                        Span{context, fid, stmts.start[k + 1]->first,
                             stmts.start[stmts.len - 1]->last},
                        diag_code::code_is_unreachable_following_a_block_terminating_statement,
                        diag_type::error));
                    dl.link(context.emplace_diagnostic(Span{context, fid, stmt},
                                                       diag_code::block_terminating_statement_here,
                                                       diag_type::note));
                }
            }
        } else {
            maybe_value_eid = solve_expr(fid, branch_lctx, branch.value, match_ctx.result_tid);
        }
        current_match = outer_match;

        if (branch.value->type == AST_EXPR_BLOCK) {
            if (!terminated) {
                const Span block_span{context, fid, branch.value};
                const auto d0 = context.emplace_diagnostic(
                    block_span, diag_code::match_branch_block_does_not_yield_a_value,
                    diag_type::error);
                const auto d1 = context.emplace_diagnostic(
                    block_span, diag_code::end_block_with_a_yield_statement, diag_type::help);
                context.link_diagnostic(d0, d1);
                poisoned = true;
                continue;
            }
        } else {
            if (maybe_value_eid.empty()) {
                poisoned = true;
                continue;
            }
            if (match_ctx.result_tid.empty()) {
                match_ctx.result_tid = infer_type_from_exec(maybe_value_eid.as_id());
            }
            block.push_back_exec(context.emplace_exec(
                ExecYield{.yield_value = push_exit_drops(block, branch_lctx, match_ctx.drop_depth,
                                                         maybe_value_eid, branch_span)},
                branch_span));
            match_ctx.exit_maps.push_back(branch_lctx.map);
        }
        const ExecId body_eid = emplace_block_exec(block, branch_lctx, branch_span);
        branch_eids.push_back(context.emplace_exec(
            ExecMatchBranch{.patterns = context.freeze_id_vec(pattern_eids), .body = body_eid},
            branch_span));
    }

    llvm::SmallVector<MoveExit> match_exits{};
    for (const MoveMapId exit_map : match_ctx.exit_maps) {
        match_exits.push_back(MoveExit{.map = exit_map, .body = {}});
    }
    write_back_moves(context, lctx.map, match_exits);

    if (poisoned || match_ctx.poisoned) {
        return {};
    }

    return context.emplace_exec(ExecMatch{.scrutinee = scrutinee_eid,
                                          .branches = context.freeze_id_vec(branch_eids),
                                          .scrutinee_tmp = maybe_tmp_did,
                                          .result_tid = match_ctx.result_tid},
                                span);
}

std::optional<RuntimeSolver::Tryable> RuntimeSolver::as_tryable(TypeId tid) {
    const Type& ty = context.type(context.try_decay(tid));
    if (!ty.holds<TypeVariant>()) {
        return std::nullopt;
    }
    const DefId did = def_visitor.visit_as_independent(ty.as<TypeVariant>().def_id);
    const auto variant = context.def(did).try_as<DefVariant>();
    if (!variant || variant->original.empty() || !context.is_intrinsic(variant->original.as_id())) {
        return std::nullopt;
    }
    const SymbolId name = context.def(variant->original.as_id()).name;
    const bool is_opt = name == context.symbol_id<"Opt">();
    if (!is_opt && name != context.symbol_id<"Res">()) {
        return std::nullopt;
    }
    // both declare the successful field first
    return Tryable{.variant = did,
                   .ok_field = context.def_id(variant->ordered_members.get(0)),
                   .fail_field = context.def_id(variant->ordered_members.get(1)),
                   .is_opt = is_opt};
}

DefId RuntimeSolver::payload_did(DefId field_did) {
    return context.def_id(context.def(field_did).as<DefVariantField>().members.get(0));
}

TypeId RuntimeSolver::payload_tid(DefId field_did) {
    return context.with_mut(context.def(payload_did(field_did)).as<DefVariable>().type_id, false);
}

OptId<ExecId> RuntimeSolver::take_payload(LexicalCtx branch_lctx, InProgressBlock& block,
                                          ExecId variant_eid, DefId field_did, Span span) {
    const TypeId tid = payload_tid(field_did);
    if (is_builtin(context.type(tid), builtin_type::voidd)) {
        return context.emplace_compt_exec(ExecComptConstant{std::monostate{}}, span);
    }
    const ExecId member_eid = context.emplace_exec(
        ExecMemberAccess{.owner = variant_eid, .member = payload_did(field_did)}, span);
    if (context.type_is_copyable(tid)) {
        return member_eid;
    }
    const DefId did
        = emplace_hidden_local(block, context.symbol_id<"payload">(), tid, span, member_eid);
    const auto maybe_move_eid = consume(branch_lctx, variant_eid);
    if (maybe_move_eid.empty()) {
        return {};
    }
    block.push_back_exec(maybe_move_eid.as_id());
    return consume(branch_lctx,
                   context.emplace_exec(ExecVariable{.def_id = did, .type_id = tid}, span));
}

OptId<ExecId> RuntimeSolver::propagate_failure(LexicalCtx branch_lctx, InProgressBlock& block,
                                               ExecId variant_eid, const Tryable& tried,
                                               const Tryable& returned, Span span) {
    llvm::SmallVector<ExecId, 1> member_inits{};
    if (!tried.is_opt) {
        auto maybe_err_eid = take_payload(branch_lctx, block, variant_eid, tried.fail_field, span);
        if (maybe_err_eid.empty()) {
            return {};
        }
        const TypeId from_tid = payload_tid(tried.fail_field);
        const TypeId into_tid = payload_tid(returned.fail_field);
        if (!context.assignable_and_inferable_from_type_to(from_tid, into_tid)) {
            maybe_err_eid = try_implicit_variant_wrap(context, maybe_err_eid.as_id(), into_tid);
        }
        if (maybe_err_eid.empty()) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic_with_message_value(
                span, diag_code::cannot_convert_value_of_type, diag_type::error,
                DiagnosticTypeToType{.from = from_tid, .to = into_tid}));
            link_return_type_note(dl);
            return {};
        }
        member_inits.push_back(maybe_err_eid.as_id());
    }
    const bool compt = member_inits.empty();
    const ExecId field_init = context.emplace_exec(
        ExecVariantFieldInit{.member_inits = context.freeze_id_vec(member_inits),
                             .variant_field_def_id = returned.fail_field},
        span, compt);
    return context.emplace_exec(
        ExecVariantInit{.payload_init = field_init,
                        .variant_def_id = returned.variant,
                        .active_member_idx = context.def(returned.fail_field).member_idx},
        span, compt);
}

OptId<ExecId> RuntimeSolver::handle_try(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_TRY);
    const ast_expr_try_t try_expr = expr->expr.try_expr;
    const Span span{context, fid, expr};

    if (has_deduced_return) {
        context.emplace_diagnostic(
            span, diag_code::cannot_try_in_a_closure_without_an_explicit_return_type,
            diag_type::error);
        return {};
    }
    const auto maybe_tried_eid = solve_place(fid, lctx, try_expr.tried);
    if (maybe_tried_eid.empty()) {
        return {};
    }
    const auto maybe_tried_tid = infer_type_from_exec(maybe_tried_eid.as_id());
    if (maybe_tried_tid.empty()) {
        return {};
    }
    const Span tried_span{context, fid, try_expr.tried};
    const auto tried = as_tryable(maybe_tried_tid.as_id());
    if (!tried) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(tried_span, diag_code::only_an_opt_or_res_can_be_tried,
                                           diag_type::error));
        dl.link(context.emplace_diagnostic_with_message_value(
            tried_span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = maybe_tried_tid.as_id()}));
        return {};
    }
    const auto returned = return_tid.has_value() ? as_tryable(return_tid.as_id()) : std::nullopt;
    if (!try_expr.or_return_tok && (!returned || returned->is_opt != tried->is_opt)) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(
            span,
            tried->is_opt ? diag_code::trying_an_opt_requires_the_function_to_return_an_opt
                          : diag_code::trying_a_res_requires_the_function_to_return_a_res,
            diag_type::error));
        link_return_type_note(dl);
        return {};
    }

    const auto scrutinee
        = hold_scrutinee(lctx, maybe_tried_eid.as_id(), payload_use::move, tried_span);
    if (!scrutinee) {
        return {};
    }
    const auto drop_depth = static_cast<HirSize>(live_defs.size());
    const auto make_branch_lctx = [this, lctx, span] {
        return LexicalCtx{.scope = context.make_small_scope(lctx.scope, span),
                          .map = context.make_persistent_move_map(lctx.map)};
    };
    const auto emplace_branch
        = [this, tried, span](DefId field_did, InProgressBlock& block, LexicalCtx branch_lctx) {
              const ExecId pattern_eid = emplace_discriminant(tried->variant, field_did, span);
              return context.emplace_exec(
                  ExecMatchBranch{.patterns = context.freeze_id_vec({pattern_eid}),
                                  .body = emplace_block_exec(block, branch_lctx, span)},
                  span);
          };

    InProgressBlock ok_block{};
    const LexicalCtx ok_lctx = make_branch_lctx();
    const auto maybe_payload_eid
        = take_payload(ok_lctx, ok_block, scrutinee->place, tried->ok_field, span);
    if (maybe_payload_eid.empty()) {
        return {};
    }
    const auto maybe_yielded_eid
        = push_exit_drops(ok_block, ok_lctx, drop_depth, maybe_payload_eid, span);
    ok_block.push_back_exec(
        context.emplace_exec(ExecYield{.yield_value = maybe_yielded_eid}, span));
    const ExecId ok_branch = emplace_branch(tried->ok_field, ok_block, ok_lctx);

    InProgressBlock fail_block{};
    const LexicalCtx fail_lctx = make_branch_lctx();
    const TypeId or_tid = return_tid.has_value() ? return_tid.as_id()
                                                 : context.type_for_builtin(builtin_type::voidd);
    const auto maybe_returned_eid
        = try_expr.or_return_tok
              ? solve_expr(fid, fail_lctx, try_expr.or_expr, or_tid)
              : propagate_failure(fail_lctx, fail_block, scrutinee->place, *tried, *returned, span);
    if (maybe_returned_eid.empty()) {
        return {};
    }
    ban_returning_ref_to_local(maybe_returned_eid.as_id());
    push_return(fail_block, fail_lctx, maybe_returned_eid, span);
    const ExecId fail_branch = emplace_branch(tried->fail_field, fail_block, fail_lctx);

    // only the successful branch gets past the match
    write_back_moves(context, lctx.map, {MoveExit{.map = ok_lctx.map, .body = {}}});

    const ExecId match_eid = context.emplace_exec(
        ExecMatch{.scrutinee = scrutinee->value,
                  .branches = context.freeze_id_vec({ok_branch, fail_branch}),
                  .scrutinee_tmp = scrutinee->tmp,
                  .result_tid = payload_tid(tried->ok_field)},
        span);
    return auto_deref_ref(context, match_eid, span);
}

void RuntimeSolver::deduce_return_type(ExecId value_eid) {
    return_tid = infer_type_from_exec(value_eid);
    if (return_tid.has_value()) {
        const Type& ty = context.type(return_tid.as_id());
        if (ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::voidd) {
            return_tid = {};
        } else { // returning a `mut` place doesn't return a `mut` value
            return_tid = context.emplace_type(ty.value, ty.span, false);
        }
    }
}

OptId<ExecId> RuntimeSolver::handle_closure(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_CLOSURE);
    const ast_expr_closure_t& closure = expr->expr.closure;
    const Span span{context, fid, expr};

    // an anonymous struct whose `invoke` method is the closure's body
    const ScopeId methods_scope = context.make_small_scope(lctx.scope, span);
    const DefId struct_did = context.register_compt_def(context.symbol_id<"closure">(), span, {},
                                                        DefStruct{.scope = methods_scope,
                                                                  .ordered_members = {},
                                                                  .contracts = {},
                                                                  .original = {},
                                                                  .maybe_generic_args = {},
                                                                  .closure_in = fn_did,
                                                                  .closure_idx = closure_cnt++});
    llvm::SmallVector<DefId> no_members{};
    context.register_ordered_defs(struct_did, no_members);
    context.defs_to_scopes().insert(struct_did, methods_scope);
    const TypeId struct_tid
        = context.emplace_type(TypeStruct{.def_id = struct_did, .gen_args_slice = {}}, span, false);

    const SymbolId invoke_sid = context.symbol_id<"invoke">();
    const DefId invoke_did = context.register_def(invoke_sid, span, struct_did);
    context.promote_mention_state_of(invoke_did, Def::mention_state::used);
    const ScopeId fn_scope = context.make_small_scope(methods_scope, span);
    context.defs_to_scopes().insert(invoke_did, fn_scope);
    context.insert_variable(methods_scope, invoke_sid, invoke_did);

    const auto params_res = def_visitor.resolve_params(fid, lctx.scope, invoke_did, closure.params);
    if (params_res.poisoned) {
        return {};
    }
    // the body can't be solved without knowing its params' types
    bool params_have_var = false;
    for (const auto param_didx : params_res.params) {
        const Def& param = context.def(param_didx);
        const TypeId param_tid = param.as<DefVariable>().type_id;
        if (!TypeTransformer<TypeContainsVar>{context}(param_tid)) {
            continue;
        }
        params_have_var = true;
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(context.type(param_tid).span,
                                           diag_code::type_deduction_not_legal_here,
                                           diag_type::error));
        dl.link(context.emplace_diagnostic(
            param.span, diag_code::non_compt_function_params_must_have_explicit_types,
            diag_type::note));
    }
    if (params_have_var) {
        for (const auto param_didx : params_res.params) {
            context.promote_mention_state_of(context.def_id(param_didx), Def::mention_state::used);
        }
        return {};
    }
    // `self` stays out of scope, so the body's `self` is the enclosing method's
    const TypeId self_tid = context.emplace_ref(struct_tid, false, span);
    const DefId self_did = context.register_def(context.symbol_id<"self">(), span, {},
                                                DefVariable{.type_id = self_tid});
    context.promote_mention_state_of(self_did, Def::mention_state::used);
    llvm::SmallVector<DefId> param_dids{self_did};
    llvm::SmallVector<TypeId> param_tids{self_tid};
    for (const auto param_didx : params_res.params) {
        const DefId did = context.def_id(param_didx);
        const Def& param = context.def(did);
        param_dids.push_back(did);
        param_tids.push_back(param.as<DefVariable>().type_id);
        context.insert_variable(fn_scope, param.name, did);
    }

    OptId<TypeId> return_tid{};
    if (closure.has_explicit_return_type) {
        return_tid
            = TypeResolver{context, def_visitor}.resolve_type(fid, lctx.scope, closure.return_type);
        if (return_tid.empty() || context.report_invalid_return_type(return_tid, false)) {
            return {};
        }
    }
    const IdSlice<DefId> params = context.freeze_id_vec(param_dids);
    context.def(invoke_did)
        .set_value(DefFunction{.params = params,
                               .param_types = context.freeze_id_vec(param_tids),
                               .return_type = return_tid,
                               .body = {},
                               .maybe_generic_args = {},
                               .discardable = false,
                               .takes_self = true});
    context.record_function_def(invoke_did);

    RuntimeSolver body_solver{context, def_visitor, invoke_did};
    body_solver.enclosing = this;
    body_solver.deducing_return = return_tid.empty();
    body_solver.has_deduced_return = return_tid.empty();
    body_solver.set_return_type(return_tid);
    body_solver.set_params(params);
    const LexicalCtx body_lctx{.scope = fn_scope, .map = context.make_persistent_move_map()};
    OptId<ExecId> body{};
    if (closure.body->type == AST_EXPR_BLOCK) {
        const auto block = body_solver.solve_block(fid, body_lctx, closure.body->expr.block.stmts,
                                                   Span{context, fid, closure.body}, true);
        if (block.has_value()) {
            body = body_solver.finish_fn_body(block.as_id(), body_lctx);
        }
    } else if (const auto value
               = body_solver.solve_expr(fid, body_lctx, closure.body, return_tid)) {
        if (return_tid.empty()) {
            body_solver.deduce_return_type(value.as_id());
        }
        body_solver.ban_returning_ref_to_local(value.as_id());
        body = body_solver.finish_fn_expr_body(value.as_id(), body_lctx, span);
    }

    DefFunction& fn = context.def(invoke_did).as<DefFunction>();
    fn.return_type = body_solver.return_tid;
    fn.body = body;
    fn.locals = context.freeze_id_vec(body_solver.get_locals());
    if (body.empty()) {
        return {};
    }
    // closures are callables, so they can name its deftypes
    if (const auto callable
        = context.look_up_type(context.root_scope(), context.symbol_id<"Callable">())) {
        (void)context.try_contract_gen_args(def_visitor, struct_tid, callable.as_id());
    }
    return context.emplace_exec(ExecStructInit{.member_inits = {}, .struct_def_id = struct_did},
                                span);
}

OptId<ExecId> RuntimeSolver::handle_ternary_if(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                               OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_TERNARY_IF);
    const ast_expr_ternary_if_t tif = expr->expr.ternary_if;
    const TypeId bool_tid = context.type_for_builtin(builtin_type::boolean);

    OptId<ExecId> maybe_cond_eid{};
    const auto before_solving_cond_diag_cnt = context.diagnostic_count();
    if (tif.compt) {
        const auto maybe_bool = solve_compt_condition(fid, lctx, tif.condition);
        if (maybe_bool.has_value()) {
            return solve_expr(fid, lctx, maybe_bool.value() ? tif.happy_expr : tif.else_expr,
                              maybe_into_tid);
        }
    } else {
        maybe_cond_eid = solve_expr(fid, lctx, tif.condition, bool_tid);
        if (maybe_cond_eid.has_value()) {
            try_warn_suspicious_assignment_in_cond(maybe_cond_eid.as_id());
        }
    }
    const auto after_solving_cond_diag_cnt = context.diagnostic_count();

    if (maybe_cond_eid.has_value()) {
        if (const std::optional<bool> maybe_compt_bool_cond
            = try_compt_bool(maybe_cond_eid.as_id());
            maybe_compt_bool_cond.has_value()) {
            const bool cond_is_true = maybe_compt_bool_cond.value();
            const bool cond_already_warned
                = after_solving_cond_diag_cnt > before_solving_cond_diag_cnt;

            if (get_canon_expr(tif.condition)->type != AST_EXPR_IN_COMPT) {
                const auto d0 = context.emplace_diagnostic(
                    context.exec(maybe_cond_eid.as_id()).span,
                    diag_code::if_condition_always_evaluates_to,
                    cond_already_warned ? diag_type::note : diag_type::warning,
                    DiagnosticMessageValue{DiagnosticSymbolAfterMessage{
                        .sid = cond_is_true ? context.symbol_id<"true">()
                                            : context.symbol_id<"false">()}},
                    cond_already_warned ? DiagnosticInfoValue{DiagnosticInfoNoPreview{}}
                                        : DiagnosticNoOtherInfo{});
                if (cond_already_warned) {
                    context.force_link_diagnostic(d0);
                } else {
                    context.force_link_diagnostic(context.emplace_diagnostic(
                        Span{context, fid, tif.if_tok},
                        diag_code::for_conditional_compilation_use_if_compt, diag_type::help));
                    context.force_link_diagnostic(context.emplace_diagnostic_with_message_value(
                        Span{context, fid, tif.if_tok}, diag_code::replace_with, diag_type::help,
                        DiagnosticSymbolAfterMessage{.sid = context.symbol_id<"if compt">()}));
                }
            }
        }
    }

    const LexicalCtx then_lctx{.scope = lctx.scope,
                               .map = context.make_persistent_move_map(lctx.map)};
    const LexicalCtx else_lctx{.scope = lctx.scope,
                               .map = context.make_persistent_move_map(lctx.map)};
    ++conditional_depth;
    const auto maybe_then_eid = solve_expr(fid, then_lctx, tif.happy_expr, maybe_into_tid);
    const auto maybe_else_eid = solve_expr(fid, else_lctx, tif.else_expr, maybe_into_tid);
    --conditional_depth;
    write_back_moves(context, lctx.map,
                     {MoveExit{.map = then_lctx.map, .body = maybe_then_eid},
                      MoveExit{.map = else_lctx.map, .body = maybe_else_eid}});

    if (maybe_cond_eid.empty() || maybe_then_eid.empty() || maybe_else_eid.empty()) {
        return {};
    }

    ExecId then_eid = maybe_then_eid.as_id();
    ExecId else_eid = maybe_else_eid.as_id();
    OptId<TypeId> maybe_result_tid = maybe_into_tid;

    if (maybe_result_tid.empty()) {
        const auto untyped_panic = [this](ExecId eid) {
            const Exec& exec = context.exec(eid);
            return exec.holds<ExecPanic>() && exec.as<ExecPanic>().result_tid.empty();
        };
        const bool then_const = context.exec(then_eid).holds<ExecConst>();
        const bool else_const = context.exec(else_eid).holds<ExecConst>();
        const bool pick_else
            = untyped_panic(then_eid) || (then_const && !else_const && !untyped_panic(else_eid));
        maybe_result_tid = infer_type_from_exec(pick_else ? else_eid : then_eid);
        if (maybe_result_tid.empty()) {
            return {};
        }

        const TypeId result_tid = maybe_result_tid.as_id();
        for (ExecId* eid : {&then_eid, &else_eid}) {
            if (untyped_panic(*eid)) {
                const Exec& exec = context.exec(*eid);
                ExecPanic panic = exec.as<ExecPanic>();
                panic.result_tid = result_tid;
                *eid = context.emplace_exec(panic, exec.span);
            }
        }
        bool cooked = false;
        for (ExecId* eid : {&then_eid, &else_eid}) {
            if (context.exec(*eid).holds<ExecConst>()) {
                if (const auto maybe_conv = context.try_convert_to(*eid, result_tid)) {
                    *eid = maybe_conv.as_id();
                }
            }
            const auto maybe_tid = infer_type_from_exec(*eid);
            if (maybe_tid.empty()) {
                cooked = true;
                continue;
            }
            if (!context.assignable_and_inferable_from_type_to(maybe_tid.as_id(), result_tid)) {
                context.emplace_diagnostic_with_message_value(
                    context.exec(*eid).span, diag_code::cannot_convert_value_of_type,
                    diag_type::error,
                    DiagnosticTypeToType{.from = maybe_tid.as_id(), .to = result_tid});

                cooked = true;
            }
        }

        if (cooked) {
            return {};
        }
    }

    return context.emplace_exec(ExecTernaryIf{.condition = maybe_cond_eid.as_id(),
                                              .then_value = then_eid,
                                              .else_value = else_eid,
                                              .result_tid = maybe_result_tid},
                                Span{context, fid, expr});
}

bool RuntimeSolver::decompose_variant(FileId fid, LexicalCtx branch_lctx, InProgressBlock& block,
                                      const ast_expr_t* decomp_expr, DefId variant_field_did,
                                      ExecId variant_eid) {
    const ast_expr_variant_decomp_t decomp = decomp_expr->expr.variant_decomp;
    if (diag_if_too_many_decomps(context, Span{context, fid, decomp_expr}, variant_field_did,
                                 decomp.vars.len)) {
        return false;
    }
    const auto members = context.def(variant_field_did).as<DefVariantField>().members;
    bool ok = true;
    bool moves_variant = false;
    for (size_t i = 0; i < decomp.vars.len; ++i) {
        const ast_param_t* var = decomp.vars.start[i];
        if (!var->valid) {
            ok = false;
            continue;
        }
        const auto maybe_written_tid = resolve_type(fid, branch_lctx, var->type);
        if (maybe_written_tid.empty()) {
            ok = false;
            continue;
        }
        const TypeId written_tid = maybe_written_tid.as_id();
        const DefId member_did = context.def_id(members.get(i));
        const TypeId member_tid = context.def(member_did).as<DefVariable>().type_id;
        const Type written_ty = context.type(written_tid);
        const bool by_ref
            = written_ty.holds<TypeRef>()
              && context.type_inferable_as(written_ty.as<TypeRef>().decayed, member_tid);
        if (!by_ref && !decomp_type_matches(context, written_tid, member_did)) {
            ok = false;
            continue;
        }
        const SymbolId name = context.symbol_id(var->name);
        const Span span{context, fid, var->first, var->last};
        ExecId rhs_eid = context.emplace_exec(
            ExecMemberAccess{.owner = variant_eid, .member = member_did}, span);
        TypeId tid = context.with_mut(member_tid, written_ty.mut);
        if (by_ref) {
            const auto maybe_borrow
                = try_checked_borrow(context, rhs_eid, context.ref_is_mut(written_ty), span);
            if (maybe_borrow.empty()) {
                ok = false;
                continue;
            }
            rhs_eid = maybe_borrow.as_id();
            tid = infer_type_from_exec(rhs_eid).as_id(); // what's written may be `&var`
        } else if (!context.type_is_copyable(member_tid)) {
            moves_variant = true;
        }
        const DefId did = context.register_def(
            name, false, false, 0, span, nullptr,
            DefVariable{.type_id = tid,
                        .allow_needless_mut = context.var_binds_ref(written_tid, member_tid)});
        context.insert_variable(branch_lctx.scope, name, did);
        push_local(block, did);
        locals.push_back(did);
        block.push_back_exec(emplace_init(did,
                                          context.mark_as_mutated(context.emplace_exec(
                                              ExecVariable{.def_id = did, .type_id = tid}, span)),
                                          rhs_eid, span));
    }
    if (ok && moves_variant) {
        const Span span{context, fid, decomp_expr};
        for (HirSize i = members.len(); i-- > decomp.vars.len;) {
            const DefId member_did = context.def_id(members.get(i));
            if (const auto eid = drop_place(
                    context.emplace_exec(
                        ExecMemberAccess{.owner = variant_eid, .member = member_did}, span),
                    context.def(member_did).as<DefVariable>().type_id, span)) {
                block.push_back_exec(eid.as_id());
            }
        }
        const auto maybe_move_eid = consume(branch_lctx, variant_eid);
        if (maybe_move_eid.empty()) {
            return false;
        }
        block.push_back_exec(maybe_move_eid.as_id());
    }
    return ok;
}

OptId<ExecId> RuntimeSolver::handle_borrow(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_BORROW);

    const auto maybe_inner_eid = solve_addressable(fid, lctx, expr->expr.borrow.borrowed);

    if (maybe_inner_eid.empty()) {
        return {};
    }

    const auto maybe_place_eid = materialize(maybe_inner_eid.as_id(), expr->expr.borrow.mut);
    if (maybe_place_eid.empty()) {
        return {};
    }
    return try_checked_borrow(context,
                              expr->expr.borrow.mut
                                  ? context.mark_as_mutated(maybe_place_eid.as_id())
                                  : maybe_place_eid.as_id(),
                              expr->expr.borrow.mut, Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_addr_of(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_ADDR_OF);

    const auto maybe_inner_eid = solve_addressable(fid, lctx, expr->expr.addr_of.inner);

    if (maybe_inner_eid.empty()) {
        return {};
    }

    const bool mut_addr_of = expr->expr.addr_of.mut;

    // make sure either:
    // - inner is an lvalue
    // or:
    // - inner is a promotable compt constant and this is an immut addr

    const bool inner_is_lvalue = context.is_lvalue(maybe_inner_eid.as_id());
    const bool inner_is_compt = context.exec(maybe_inner_eid.as_id()).compt;

    if (!inner_is_lvalue && !inner_is_compt) {
        const Exec& exec = context.exec(maybe_inner_eid.as_id());
        context.emplace_diagnostic(exec.span, diag_code::cannot_take_address_of_temporary_value,
                                   diag_type::error);
        return {};
    }

    const auto maybe_inner_tid = context.infer_type_from_exec(maybe_inner_eid.as_id());
    if (maybe_inner_tid.empty()) {
        return {};
    }

    // same inner mut rule as &mut
    const Type& inner_ty = context.type(maybe_inner_tid.as_id());
    if (mut_addr_of && !(inner_ty.holds<TypeRef>() ? context.ref_is_mut(inner_ty) : inner_ty.mut)) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            context.exec(maybe_inner_eid.as_id()).span,
            diag_code::cannot_take_a_mutable_address_of_immutable_value_of_type, diag_type::error,
            DiagnosticTypeAfterMessage{.tid = maybe_inner_tid.as_id()}));
        if (const auto maybe_did = context.try_def_for_exec(maybe_inner_eid.as_id())) {
            const Def& def = context.def(maybe_did.as_id());
            dl.link(context.emplace_diagnostic_with_message_value(
                def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def.name}));
        }
        return {};
    }

    return context.emplace_exec(
        ExecAddrOf{.addressed = context.mark_as_mutated(maybe_inner_eid.as_id()),
                   .mut = mut_addr_of},
        Span{context, fid, expr});
}

namespace {
/// the constant `1` of the given builtin type, or none if ++/-- is not viable on that type
[[nodiscard]] std::optional<ConstantValue> inc_dec_one_for(builtin_type bt) {
    switch (bt) {
    case builtin_type::u8:
        return ConstantValue{uint8_t{1}};
    case builtin_type::i8:
        return ConstantValue{int8_t{1}};
    case builtin_type::u16:
        return ConstantValue{uint16_t{1}};
    case builtin_type::i16:
        return ConstantValue{int16_t{1}};
    case builtin_type::u32:
        return ConstantValue{uint32_t{1}};
    case builtin_type::i32:
        return ConstantValue{int32_t{1}};
    case builtin_type::u64:
        return ConstantValue{uint64_t{1}};
    case builtin_type::i64:
        return ConstantValue{int64_t{1}};
    case builtin_type::f32:
        return ConstantValue{float{1}};
    case builtin_type::f64:
        return ConstantValue{double{1}};
    case builtin_type::voidd:
    case builtin_type::str:
    case builtin_type::nullpointer:
    case builtin_type::boolean:
        break;
    }
    return std::nullopt;
}
} // namespace

OptId<ExecId> RuntimeSolver::handle_preunary(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_PRE_UNARY);

    const Span op_span{context, fid, expr->expr.unary.op};
    const auto maybe_op = token_to_unary_op(expr->expr.unary.op);
    if (!maybe_op.has_value()) {
        context.emplace_diagnostic(op_span, diag_code::invalid_operand_for_unary_expression,
                                   diag_type::error);
        return {};
    }
    const unary_op op = maybe_op.value();

    switch (op) {
    case unary_op::inc:
    case unary_op::dec:
        return handle_inc_dec(fid, lctx, expr, op, /*post*/ false);
    case unary_op::plus:
    case unary_op::minus:
    case unary_op::bool_not:
    case unary_op::bit_not:
        break;
    }

    const auto maybe_inner_eid = solve_expr(fid, lctx, expr->expr.unary.expr);
    if (maybe_inner_eid.empty()) {
        return {};
    }

    const ExecId inner_eid = maybe_inner_eid.as_id();

    // fold constants thru the compt solver
    if (context.exec(inner_eid).holds<ExecConst>()) {
        return ComptExprSolver{def_visitor}.solve_preunary_exec(op, op_span, inner_eid);
    }

    const auto maybe_inner_tid = context.infer_type_from_exec(inner_eid);
    if (maybe_inner_tid.empty()) {
        return {};
    }
    const TypeId inner_tid = maybe_inner_tid.as_id();

    bool viable{};
    std::optional<builtin_type> maybe_unsigned_bt{};
    {
        const Type& ty = context.type(inner_tid);
        if (ty.holds<TypeBuiltin>()) {
            const builtin_type bt = ty.as<TypeBuiltin>().type;
            viable = builtin_type_has_unary_op(bt, op);
            if (op == unary_op::minus && is_unsigned_builtin(bt)) {
                maybe_unsigned_bt = bt;
            }
        }
    }
    if (maybe_unsigned_bt.has_value()) {
        diag_unsigned_negation(context, Span{context, fid, expr}, maybe_unsigned_bt.value());
        return {};
    }
    if (!viable) {
        diag_invalid_unary_operand(context, op_span, context.exec(inner_eid).span, inner_tid);
        return {};
    }

    return context.emplace_exec(ExecUnary{.operand = inner_eid, .op = op},
                                Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_postunary(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_POST_UNARY);

    switch (expr->expr.unary.op->type) {
    case TOK_INC:
        return handle_inc_dec(fid, lctx, expr, unary_op::inc, /*post*/ true);
    case TOK_DEC:
        return handle_inc_dec(fid, lctx, expr, unary_op::dec, /*post*/ true);
    case TOK_DEREF:
        return handle_deref(fid, lctx, expr);
    default:
        context.emplace_diagnostic(Span{context, fid, expr->expr.unary.op},
                                   diag_code::invalid_operand_for_unary_expression,
                                   diag_type::error);
        return {};
    }
}

OptId<ExecId> RuntimeSolver::handle_deref(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_POST_UNARY && expr->expr.unary.op->type == TOK_DEREF);

    const auto maybe_inner_eid = solve_place(fid, lctx, expr->expr.unary.expr);
    if (maybe_inner_eid.empty()) {
        return {};
    }
    const ExecId inner_eid = maybe_inner_eid.as_id();

    const auto maybe_inner_tid = context.infer_type_from_exec(inner_eid);
    if (maybe_inner_tid.empty()) {
        return {};
    }
    const TypeId inner_tid = maybe_inner_tid.as_id();

    // only typed pointers (not refs, which are auto-dereferenced, nor null or *void) can be
    // dereferenced
    bool ptr_viable{};
    {
        const Type& ty = context.type(inner_tid);
        if (ty.holds<TypePtr>()) {
            const Type& pointee = context.type(ty.as<TypePtr>().inner);
            ptr_viable = !pointee.holds<TypeBuiltin>()
                         || pointee.as<TypeBuiltin>().type != builtin_type::voidd;
        }
    }

    if (!ptr_viable) {
        diag_invalid_unary_operand(context, Span{context, fid, expr->expr.unary.op},
                                   context.exec(inner_eid).span, inner_tid);
        return {};
    }

    // unlike refs, top level ptr mut only means the ptr is rebindable, so the pointee type
    // carries its own mutability
    const Span span{context, fid, expr};
    return auto_deref_ref(
        context, context.emplace_exec(ExecDeref{.dereferenced = inner_eid, .mut = false}, span),
        span);
}

OptId<ExecId> RuntimeSolver::solve_intrinsic_ptr(FileId fid, LexicalCtx lctx,
                                                 const ast_expr_t* expr) {
    const auto maybe_ptr_eid = solve_expr(fid, lctx, expr->expr.ptr_intrinsic.ptr);
    if (maybe_ptr_eid.empty()) {
        return {};
    }
    const auto maybe_ptr_tid = infer_type_from_exec(maybe_ptr_eid.as_id());
    if (maybe_ptr_tid.empty()) {
        return {};
    }
    if (!context.type(maybe_ptr_tid.as_id()).holds<TypePtr>()) {
        diag_invalid_unary_operand(context, Span{context, fid, expr->first},
                                   context.exec(maybe_ptr_eid.as_id()).span, maybe_ptr_tid.as_id());
        return {};
    }
    return maybe_ptr_eid;
}

OptId<ExecId> RuntimeSolver::handle_ptr_read(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    const auto maybe_ptr_eid = solve_intrinsic_ptr(fid, lctx, expr);
    if (maybe_ptr_eid.empty()) {
        return {};
    }
    return context.emplace_exec(
        ExecDeref{.dereferenced = maybe_ptr_eid.as_id(), .mut = false, .read = true},
        Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_forward(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    const auto maybe_eid = solve_addressable(fid, lctx, expr->expr.ptr_intrinsic.ptr);
    if (maybe_eid.empty()) {
        return {};
    }
    // a reference is passed on as itself rather than as what it refers to
    if (const auto deref = context.exec(maybe_eid.as_id()).try_as<ExecDeref>();
        deref && !deref.value().read) {
        const auto maybe_tid = infer_type_from_exec(deref.value().dereferenced);
        if (maybe_tid.has_value() && context.type(maybe_tid.as_id()).holds<TypeRef>()) {
            return deref.value().dereferenced;
        }
    }
    return maybe_eid;
}

OptId<ExecId> RuntimeSolver::handle_forget(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    const auto maybe_eid = solve_expr(fid, lctx, expr->expr.ptr_intrinsic.ptr);
    const auto maybe_moved = maybe_eid ? consume(lctx, maybe_eid.as_id()) : OptId<ExecId>{};
    if (maybe_moved.empty()) {
        return {};
    }
    // moved into a void block, so it's never destructed
    InProgressBlock block{.defs = {}, .execs = {maybe_moved.as_id()}};
    return emplace_block_exec(block, lctx, Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_panic(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                          OptId<TypeId> maybe_into_tid) {
    OptId<ExecId> maybe_msg_eid{};
    if (expr->expr.panic.inner) {
        maybe_msg_eid = solve_expr(fid, lctx, expr->expr.panic.inner,
                                   context.type_for_builtin(builtin_type::str));
        if (maybe_msg_eid.empty()) {
            return {};
        }
    }
    const Span span{context, fid, expr};
    const bool todo = expr->type == AST_EXPR_TUDU;
    if (todo) {
        OptId<SymbolId> maybe_sid{};
        if (maybe_msg_eid.has_value()) {
            const Exec& msg = context.exec(maybe_msg_eid.as_id());
            if (msg.holds<ExecConst>() && msg.as<ExecConst>().holds<SymbolId>()) {
                maybe_sid = msg.as<ExecConst>().as<SymbolId>();
            }
        }
        context.do_todo_diagnostic(span, maybe_sid, diag_type::warning);
    }
    return context.emplace_exec(
        ExecPanic{.message = maybe_msg_eid, .result_tid = maybe_into_tid, .todo = todo}, span);
}

OptId<ExecId> RuntimeSolver::handle_assert(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    const ast_expr_static_assert_t& ast = expr->expr.static_assert_expr;
    const Span span{context, fid, expr};
    const TypeId bool_tid = context.type_for_builtin(builtin_type::boolean);
    const LexicalCtx cond_lctx{.scope = lctx.scope,
                               .map = context.make_persistent_move_map(lctx.map)};
    // always solved so builds agree on errors, but conditional since release never runs it
    ++conditional_depth;
    const auto maybe_cond_eid = solve_expr(fid, cond_lctx, ast.inner, bool_tid);
    const LexicalCtx msg_lctx{.scope = lctx.scope,
                              .map = context.make_persistent_move_map(cond_lctx.map)};
    const auto maybe_msg_eid = ast.maybe_string
                                   ? solve_expr(fid, msg_lctx, ast.maybe_string,
                                                context.type_for_builtin(builtin_type::str))
                                   : context.emplace_compt_exec(
                                         ExecConst{context.symbol_id<"assertion failed">()}, span);
    --conditional_depth;
    write_back_moves(context, lctx.map, {MoveExit{.map = cond_lctx.map, .body = {}}},
                     /*has_unchanged_path=*/true);
    if (maybe_cond_eid.empty() || maybe_msg_eid.empty()) {
        return {};
    }
    const ExecId passed = context.emplace_compt_exec(ExecConst{true}, span);
    if (!context.is_debug_build()) {
        return passed;
    }
    const ExecId failed
        = context.emplace_exec(ExecPanic{.message = maybe_msg_eid, .result_tid = bool_tid}, span);
    return context.emplace_exec(ExecTernaryIf{.condition = maybe_cond_eid.as_id(),
                                              .then_value = passed,
                                              .else_value = failed,
                                              .result_tid = bool_tid},
                                span);
}

OptId<ExecId> RuntimeSolver::handle_ptr_write(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    const auto maybe_ptr_eid = solve_intrinsic_ptr(fid, lctx, expr);
    if (maybe_ptr_eid.empty()) {
        return {};
    }
    const ExecId ptr_eid = maybe_ptr_eid.as_id();
    const TypeId pointee_tid
        = context.type(infer_type_from_exec(ptr_eid).as_id()).as<TypePtr>().inner;
    if (!context.type(pointee_tid).mut) {
        context.emplace_diagnostic(context.exec(ptr_eid).span,
                                   diag_code::immutable_value_is_not_assignable, diag_type::error);
        return {};
    }
    const auto maybe_value_eid = solve_expr(fid, lctx, expr->expr.ptr_intrinsic.value, pointee_tid);
    if (maybe_value_eid.empty()) {
        return {};
    }
    const ExecId place_eid = context.emplace_exec(ExecDeref{.dereferenced = ptr_eid, .mut = false},
                                                  context.exec(ptr_eid).span);
    context.mark_as_mutated(place_eid);
    return context.emplace_exec(ExecAssignment{.lhs = place_eid, .rhs = maybe_value_eid.as_id()},
                                Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_inc_dec(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                            unary_op op, bool post) {
    assert(expr->type == AST_EXPR_PRE_UNARY || expr->type == AST_EXPR_POST_UNARY);
    assert(op == unary_op::inc || op == unary_op::dec);

    const auto maybe_lhs_eid = solve_place(fid, lctx, expr->expr.unary.expr);
    if (maybe_lhs_eid.empty()) {
        return {};
    }
    const ExecId lhs_eid = context.mark_as_mutated(maybe_lhs_eid.as_id());

    const Span lhs_span = context.exec(lhs_eid).span;

    if (!context.is_lvalue(lhs_eid)) {
        context.emplace_diagnostic(lhs_span, diag_code::cannot_assign_to_temporary_value,
                                   diag_type::error);
        return {};
    }

    const auto maybe_lhs_tid = context.infer_type_from_exec(lhs_eid);
    if (maybe_lhs_tid.empty()) {
        return {};
    }
    const TypeId lhs_tid = maybe_lhs_tid.as_id();

    // figure out the constant 1 to add/subtract
    std::optional<ConstantValue> maybe_one{};
    bool lhs_mut{};
    {
        const Type& ty = context.type(lhs_tid);
        lhs_mut = ty.mut;
        if (ty.holds<TypeBuiltin>()) {
            maybe_one = inc_dec_one_for(ty.as<TypeBuiltin>().type);
        } else if (ty.holds<TypePtr>()) { // fn ptrs aren't viable
            const Type& pointee = context.type(ty.as<TypePtr>().inner);
            const bool void_pointee = pointee.holds<TypeBuiltin>()
                                      && pointee.as<TypeBuiltin>().type == builtin_type::voidd;
            if (!void_pointee) {
                // increment by the pointed to type's width
                // try_inner safe here cuz TypePtr
                maybe_one
                    = context.usize_value(context.layout_for_type(ty.try_inner().as_id()).width);
            }
        }
    }

    if (!maybe_one.has_value()) {
        diag_invalid_unary_operand(context, Span{context, fid, expr->expr.unary.op}, lhs_span,
                                   lhs_tid);
        return {};
    }

    if (!lhs_mut) {
        auto d0 = context.emplace_diagnostic(lhs_span, diag_code::immutable_value_is_not_assignable,
                                             diag_type::error);
        const auto maybe_did = context.try_def_for_exec(lhs_eid);
        if (maybe_did.has_value()) {
            const Def& def = context.def(maybe_did.as_id());
            auto d1 = context.emplace_diagnostic_with_message_value(
                def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def.name});
            context.link_diagnostic(d0, d1);
        }
        // like borrowing, this doesn't poison anything beyond this expr, so keep going
    }

    const Span op_span{context, fid, expr->expr.unary.op};
    const ExecId one_eid = context.emplace_compt_exec(ExecConst{maybe_one.value()}, op_span);

    return context.emplace_exec(
        ExecCompoundAssignment{.lhs = lhs_eid,
                               .rhs = one_eid,
                               .op = (op == unary_op::inc) ? binary_op::plus : binary_op::minus,
                               .yield_old = post},
        Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_binary_expr(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                                OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_BINARY);

    ComptBinaryOp maybe_bin_op{expr->expr.binary.op};

    if (maybe_bin_op.holds<InvalidOp>()) {
        return {};
    }
    if (maybe_bin_op.holds<assign_op>()) {
        return handle_assign(fid, lctx, expr);
    }
    if (maybe_bin_op.holds<access_op>()) {
        return handle_access(fid, lctx, expr, maybe_bin_op.as<access_op>(), maybe_into_tid);
    }
    if (maybe_bin_op.holds<binary_op>()) {
        return handle_arithmetic_logical_or_bool_binary(fid, lctx, expr,
                                                        maybe_bin_op.as<binary_op>());
    }
    if (maybe_bin_op.holds<is_as_op>()) {
        if (maybe_bin_op.as<is_as_op>() == is_as_op::is) {
            return handle_is(fid, lctx, expr);
        }
        assert(maybe_bin_op.as<is_as_op>() == is_as_op::as);
        return handle_as(fid, lctx, expr);
    }
    return {};
}

namespace {
[[nodiscard]] std::optional<binary_op> compound_assign_op_to_binary_op(assign_op op) {
    switch (op) {
    case assign_op::assign_eq:
        return std::nullopt;
    case assign_op::assign_plus_eq:
        return binary_op::plus;
    case assign_op::assign_minus_eq:
        return binary_op::minus;
    case assign_op::assign_mult_eq:
        return binary_op::multiply;
    case assign_op::assign_div_eq:
        return binary_op::divide;
    case assign_op::assign_mod_eq:
        return binary_op::modulo;
    case assign_op::assign_and_eq:
        return binary_op::bit_and;
    case assign_op::assign_or_eq:
        return binary_op::bit_or;
    case assign_op::assign_xor_eq:
        return binary_op::bit_xor;
    case assign_op::assign_lsh_eq:
        return binary_op::left_bitshift;
    case assign_op::assign_rsh_eq:
        return binary_op::right_shift;
    }
    std::unreachable();
}
} // namespace

OptId<ExecId> RuntimeSolver::handle_assign(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_BINARY);

    const ast_expr_t* lhs_expr = expr->expr.binary.lhs;
    while (lhs_expr->type == AST_EXPR_GROUPING) {
        lhs_expr = lhs_expr->expr.grouping.expr;
    }
    const bool plain_assign
        = ComptBinaryOp{expr->expr.binary.op}.as<assign_op>() == assign_op::assign_eq;
    const auto maybe_lhs_eid = plain_assign && lhs_expr->type == AST_EXPR_ID
                                   ? handle_any_id(fid, lctx, lhs_expr, /*check_moved=*/false)
                                   : solve_place(fid, lctx, lhs_expr);
    if (maybe_lhs_eid.empty()) {
        return {};
    }
    context.mark_as_mutated(maybe_lhs_eid.as_id());
    const auto maybe_lhs_tid = infer_type_from_exec(maybe_lhs_eid.as_id());
    if (maybe_lhs_tid.empty()) {
        return {};
    }

    const auto maybe_compound_op
        = compound_assign_op_to_binary_op(ComptBinaryOp{expr->expr.binary.op}.as<assign_op>());

    const bool ptr_arith = maybe_compound_op.has_value()
                           && (maybe_compound_op.value() == binary_op::plus
                               || maybe_compound_op.value() == binary_op::minus)
                           && context.type(maybe_lhs_tid.as_id()).holds<TypePtr>();

    const bool compound_op_viable = [&] {
        if (!maybe_compound_op.has_value() || ptr_arith) {
            return true;
        }
        const Type& lhs_ty = context.type(maybe_lhs_tid.as_id());
        return lhs_ty.holds<TypeBuiltin>() && lhs_ty.as<TypeBuiltin>().type != builtin_type::str
               && builtin_type_has_binary_op(lhs_ty.as<TypeBuiltin>().type,
                                             maybe_compound_op.value());
    }();

    const TypeId rhs_target_tid = ptr_arith ? context.usize_type() : maybe_lhs_tid.as_id();

    const auto maybe_rhs_eid = compound_op_viable
                                   ? solve_expr(fid, lctx, expr->expr.binary.rhs, rhs_target_tid)
                                   : solve_expr(fid, lctx, expr->expr.binary.rhs);
    if (maybe_rhs_eid.empty()) {
        return {};
    }
    const auto maybe_rhs_tid = infer_type_from_exec(maybe_rhs_eid.as_id());
    if (maybe_rhs_tid.empty()) {
        return {};
    }

    if (!compound_op_viable) {
        context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::incompatible_types_for_binary_operator_colon,
            diag_type::error,
            DiagnosticTypeAndTypeForBinaryOp{.lhs_tid = maybe_lhs_tid.as_id(),
                                             .rhs_tid = maybe_rhs_tid.as_id(),
                                             .op = maybe_compound_op.value()});
        return {};
    }

    // lvalue check cuz ofc
    if (!context.is_lvalue(maybe_lhs_eid.as_id())) {
        context.emplace_diagnostic(Span{context, fid, expr->expr.binary.lhs},
                                   diag_code::cannot_assign_to_temporary_value, diag_type::error);
        return {};
    }

    // immut check
    if (!context.type(maybe_lhs_tid.as_id()).mut) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(Span{context, fid, expr->expr.binary.lhs},
                                           diag_code::immutable_value_is_not_assignable,
                                           diag_type::error));
        const auto maybe_did = context.try_def_for_exec(maybe_lhs_eid.as_id());
        if (maybe_did) {
            const Def& d = context.def(maybe_did.as_id());
            dl.link(context.emplace_diagnostic_with_message_value(
                d.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = d.name}));
        }
        return {};
    }

    // direct type check
    if (!context.assignable_from_type_to(maybe_rhs_tid.as_id(), rhs_target_tid)) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            Span{context, fid, expr}, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = maybe_rhs_tid.as_id(), .to = rhs_target_tid}));
        const auto maybe_lhs_did = context.try_def_for_exec(maybe_lhs_eid.as_id());
        if (maybe_lhs_did) {
            const Def& d = context.def(maybe_lhs_did.as_id());
            dl.link(context.emplace_diagnostic_with_message_value(
                d.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolAfterMessage{.sid = d.name}));
        }
        const auto maybe_rhs_did = context.try_def_for_exec(maybe_rhs_eid.as_id());
        if (maybe_rhs_did) {
            const Def& d = context.def(maybe_rhs_did.as_id());
            dl.link(context.emplace_diagnostic_with_message_value(
                d.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolAfterMessage{.sid = d.name}));
        }
        return {};
    }
    if (ptr_arith) {
        const Type& pointee = context.type(context.type(maybe_lhs_tid.as_id()).as<TypePtr>().inner);
        if (pointee.holds<TypeBuiltin>() && pointee.as<TypeBuiltin>().type == builtin_type::voidd) {
            context.emplace_diagnostic_with_message_value(
                Span{context, fid, expr}, diag_code::incompatible_types_for_binary_operator_colon,
                diag_type::error,
                DiagnosticTypeAndTypeForBinaryOp{.lhs_tid = maybe_lhs_tid.as_id(),
                                                 .rhs_tid = maybe_rhs_tid.as_id(),
                                                 .op = maybe_compound_op.value()});
            return {};
        }
        const auto maybe_scaled_eid
            = scale_ptr_offset(maybe_lhs_tid.as_id(), maybe_rhs_eid.as_id());
        if (maybe_scaled_eid.empty()) {
            return {};
        }
        return context.emplace_exec(ExecCompoundAssignment{.lhs = maybe_lhs_eid.as_id(),
                                                           .rhs = maybe_scaled_eid.as_id(),
                                                           .op = maybe_compound_op.value(),
                                                           .yield_old = false},
                                    Span{context, fid, expr});
    }
    if (maybe_compound_op.has_value()) {
        if (guard_compt_rhs_operand(context.type(maybe_lhs_tid.as_id()).as<TypeBuiltin>().type,
                                    maybe_compound_op.value(), maybe_rhs_eid.as_id())) {
            return {};
        }
        return context.emplace_exec(ExecCompoundAssignment{.lhs = maybe_lhs_eid.as_id(),
                                                           .rhs = maybe_rhs_eid.as_id(),
                                                           .op = maybe_compound_op.value(),
                                                           .yield_old = false},
                                    Span{context, fid, expr});
    }

    OptId<DefId> maybe_flag{};
    if (const auto var = context.exec(maybe_lhs_eid.as_id()).try_as<ExecVariable>()) {
        const DefId did = var.value().def_id;
        if (context.moved(lctx.map, did)) {
            maybe_flag = drop_flag_for(did);
            context.move_map(lctx.map).reinit(did);
        } else if (const Owned* o = find_owned(did)) {
            maybe_flag = o->flag;
        }
    }
    return context.emplace_exec(
        ExecAssignment{.lhs = maybe_lhs_eid.as_id(),
                       .rhs = maybe_rhs_eid.as_id(),
                       .drop_old_glue = context.drop_glue_for(maybe_lhs_tid.as_id()),
                       .drop_flag = maybe_flag},
        Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::handle_is(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                       IsDecompTarget* decomp_target) {
    assert(expr->type == AST_EXPR_BINARY);

    const auto maybe_lhs_eid = solve_place(fid, lctx, expr->expr.binary.lhs);
    if (maybe_lhs_eid.empty()) {
        return {};
    }

    const auto maybe_lhs_tid = infer_type_from_exec(maybe_lhs_eid.as_id());
    if (maybe_lhs_tid.empty()) {
        return {};
    }

    const Exec& lhs_exec = context.exec(maybe_lhs_eid.as_id());
    const Type& ty = context.type(maybe_lhs_tid.as_id());

    if (!ty.holds<TypeVariant>()) {
        const auto d0 = context.emplace_diagnostic(
            lhs_exec.span, diag_code::cannot_use_is_for_non_variant_values, diag_type::error,
            DiagnosticSubCode{.sub_code = diag_code::not_a_variant});
        const auto d1 = context.emplace_diagnostic_with_message_value(
            lhs_exec.span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = maybe_lhs_tid.as_id()});
        context.link_diagnostic(d0, d1);
        return {};
    }
    const auto* pattern_expr = expr->expr.binary.rhs;
    if (pattern_expr->type != AST_EXPR_VARIANT_DECOMP) {
        return {}; // poisoned
    }
    const DefId variant_did = def_visitor.visit_as_independent(ty.as<TypeVariant>().def_id);
    if (!context.def(variant_did).holds<DefVariant>()) {
        return {};
    }
    const auto sid_slice = context.symbol_slice(pattern_expr->expr.variant_decomp.id);
    const auto scope = context.def(variant_did).template as<DefVariant>().scope;
    const auto maybe_var_field = context.look_up_scoped_type(
        scope, sid_slice, Span{context, fid, pattern_expr}, &def_visitor);
    if (maybe_var_field.empty()) {
        context.emplace_diagnostic(
            Span{context, fid, pattern_expr}, diag_code::identifer_does_not_name_a_valid_pattern,
            diag_type::error, DiagnosticSubCode{.sub_code = diag_code::not_a_variant_field});
        return {};
    }

    const DefId hopefully_var_field = maybe_var_field.as_id();

    if (!context.def(hopefully_var_field).template holds<DefVariantField>()) {
        context.emplace_diagnostic(
            Span{context, fid, pattern_expr}, diag_code::identifer_does_not_name_a_valid_pattern,
            diag_type::error, DiagnosticSubCode{.sub_code = diag_code::not_a_variant_field});
        return {};
    }

    DiagLinker dl{context};

    const bool decomposes = pattern_expr->expr.variant_decomp.vars.len != 0;
    if (decomposes) {
        if (!decomp_target) {
            Span span{context, fid, pattern_expr};
            dl.link(context.emplace_diagnostic(
                span, diag_code::variant_decomposition_not_allowed_here, diag_type::error));
            dl.link(context.emplace_diagnostic_with_message_value(
                span, diag_code::replace_with, diag_type::help,
                DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice}));
        }
    }

    if (!context.check_variant_field_has_parent(dl, hopefully_var_field,
                                                ty.as<TypeVariant>().def_id,
                                                Span{context, fid, pattern_expr})) {
        return {};
    }

    const Span lhs_span = lhs_exec.span;
    const DefId lhs_variant_did = ty.as<TypeVariant>().def_id;
    const auto maybe_scrutinee = hold_scrutinee(
        lctx, maybe_lhs_eid.as_id(),
        decomp_target ? payload_use_of(pattern_expr, hopefully_var_field) : payload_use::none,
        lhs_span);
    if (!maybe_scrutinee) {
        return {};
    }
    if (decomposes && decomp_target
        && !decompose_variant(fid, decomp_target->then_lctx, decomp_target->then_block,
                              pattern_expr, hopefully_var_field, maybe_scrutinee->place)) {
        return {};
    }

    ExecId discrim_eid
        = context.emplace_exec(ExecBuiltinAccess{.from = maybe_scrutinee->value,
                                                 .kind = builtin_access::variant_discriminant},
                               lhs_span);
    const Def& variant_def = context.def(lhs_variant_did);
    ExecId field_value_eid = context.emplace_exec(
        ExecConst{context.def(hopefully_var_field).member_idx}
            .try_down_convert_to(variant_def.as<DefVariant>().type_of_discriminant())
            .value(),
        lhs_span);

    return context.emplace_exec(
        ExecBinary{.lhs = discrim_eid, .rhs = field_value_eid, .op = binary_op::bool_equal},
        Span{context, fid, expr});
}
OptId<ExecId> RuntimeSolver::handle_as(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_BINARY);

    const auto maybe_lhs_eid = solve_expr(fid, lctx, expr->expr.binary.lhs);
    if (maybe_lhs_eid.empty()) {
        return {};
    }

    const ast_expr_t* rhs_expr = expr->expr.binary.rhs;
    if (rhs_expr->type != AST_EXPR_TYPE) {
        return {}; // poisoned
    }

    const auto maybe_into_tid = resolve_type(fid, lctx, rhs_expr->expr.type_expr.type);
    if (maybe_into_tid.empty()) {
        return {};
    }

    const auto maybe_lhs_tid = infer_type_from_exec(maybe_lhs_eid.as_id());
    if (maybe_lhs_tid.empty()) {
        return {};
    }

    // try constant fold
    if (context.exec(maybe_lhs_eid.as_id()).compt) {
        return ComptExprSolver{def_visitor}.solve_builtin_cast(maybe_lhs_eid.as_id(),
                                                               maybe_into_tid.as_id());
    }

    Span span{context, fid, expr};
    if (!context.type_castable_to(maybe_lhs_tid.as_id(), maybe_into_tid.as_id())) {
        context.emplace_diagnostic_with_message_value(
            span, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = maybe_lhs_tid.as_id(), .to = maybe_into_tid.as_id()});
        return {};
    }

    return context.emplace_exec(
        ExecCast{.exec = maybe_lhs_eid.as_id(), .target_tid = maybe_into_tid.as_id()}, span);
}

OptId<ExecId> RuntimeSolver::handle_subscript(FileId fid, LexicalCtx lctx, const ast_expr_t* expr) {
    assert(expr->type == AST_EXPR_SUBSCRIPT);

    const auto maybe_base_eid = solve_place(fid, lctx, expr->expr.subscript.lhs);
    if (maybe_base_eid.empty()) {
        return {}; // poisoned
    }
    const ExecId base_eid = maybe_base_eid.as_id();

    const auto maybe_base_tid = infer_type_from_exec(base_eid);
    if (maybe_base_tid.empty()) {
        return {};
    }
    const TypeId base_tid = maybe_base_tid.as_id();

    if (const ast_expr_t* range_expr = slice_range_expr(expr->expr.subscript.subexpr)) {
        return handle_slice_subscript(fid, lctx, expr, base_eid, base_tid, range_expr);
    }

    bool indexable{};
    bool void_ptr{};
    {
        const Type& ty = context.type(base_tid);
        if (ty.holds_any_of<TypeSlice, TypeArr>()
            || (ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::str)) {
            indexable = true;
        } else if (ty.holds<TypePtr>()) {
            const Type& pointee = context.type(ty.as<TypePtr>().inner);
            void_ptr = pointee.holds<TypeBuiltin>()
                       && pointee.as<TypeBuiltin>().type == builtin_type::voidd;
            indexable = !void_ptr;
        }
    }

    const Span base_span = context.exec(base_eid).span;
    if (!indexable) {
        if (void_ptr) {
            context.emplace_diagnostic(
                base_span, diag_code::cannot_dereference_value_of_type, diag_type::error,
                DiagnosticTypeAfterMessage{.tid = base_tid},
                DiagnosticSubCode{.sub_code = diag_code::void_pointers_cannot_be_dereferenced});
            return {};
        }
        auto d0 = context.emplace_diagnostic(base_span, diag_code::value_is_not_indexable,
                                             diag_type::error);
        auto d1 = context.emplace_diagnostic_with_message_value(
            base_span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = base_tid});
        context.link_diagnostic(d0, d1);
        return {};
    }

    // solve_expr w/ an into type emits the conversion diagnostic itself
    const auto maybe_idx_eid
        = solve_expr(fid, lctx, expr->expr.subscript.subexpr, context.usize_type());
    if (maybe_idx_eid.empty()) {
        return {};
    }

    // fold when both the base (a list literal or str) and the index are compt
    if (const Exec& idx_exec = context.exec(maybe_idx_eid.as_id());
        idx_exec.compt && idx_exec.holds<ExecConst>()) {
        const Exec& base_exec = context.exec(base_eid);
        const Span idx_span{context, fid, expr->expr.subscript.subexpr};
        const Span expr_span{context, fid, expr};
        if (base_exec.compt && base_exec.is_list()) {
            return fold_compt_list_subscript(context, base_eid, maybe_idx_eid.as_id(), idx_span,
                                             expr_span);
        }
        if (base_exec.compt && base_exec.holds<ExecConst>()
            && base_exec.as<ExecConst>().holds<SymbolId>()) {
            return fold_compt_str_subscript(context, base_eid, maybe_idx_eid.as_id(), idx_span,
                                            expr_span);
        }
        // runtime arrays still have a statically known size, so bounds check compt indices
        if (const Type& base_ty = context.type(base_tid);
            base_ty.holds<TypeArr>()
            && diag_if_compt_subscript_out_of_bounds(
                context, compt_subscript_idx(context, maybe_idx_eid.as_id()),
                base_ty.as<TypeArr>().canonical_size, idx_span)) {
            return {};
        }
    }

    const Span span{context, fid, expr};
    return auto_deref_ref(
        context,
        context.emplace_exec(ExecSubscript{.base = base_eid, .index = maybe_idx_eid.as_id()}, span),
        span);
}

OptId<ExecId> RuntimeSolver::handle_slice_subscript(FileId fid, LexicalCtx lctx,
                                                    const ast_expr_t* expr, ExecId base_eid,
                                                    TypeId base_tid, const ast_expr_t* range_expr) {
    const Type& base_ty = context.type(base_tid);
    const bool is_str
        = base_ty.holds<TypeBuiltin>() && base_ty.as<TypeBuiltin>().type == builtin_type::str;
    const bool compt_str = is_str && is_compt_str_const(context, base_eid);
    const auto is_void = [&](TypeId tid) {
        const Type& ty = context.type(tid);
        return ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::voidd;
    };
    const bool sliceable_ptr = base_ty.holds<TypePtr>() && !is_void(base_ty.as<TypePtr>().inner);
    if (!is_str && !base_ty.holds_any_of<TypeArr, TypeSlice>() && !sliceable_ptr) {
        const Span base_span = context.exec(base_eid).span;
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(base_span, diag_code::value_is_not_sliceable,
                                           diag_type::error));
        dl.link(context.emplace_diagnostic_with_message_value(
            base_span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = base_tid}));
        return {};
    }
    const std::optional<size_t> known_len
        = base_ty.holds<TypeArr>() ? std::optional{base_ty.as<TypeArr>().canonical_size}
          : compt_str
              ? std::optional{context.symbol(context.exec(base_eid).as<ExecConst>().as<SymbolId>())
                                  .size()}
              : std::nullopt;

    const auto maybe_start_eid
        = solve_expr(fid, lctx, range_expr->expr.binary.lhs, context.usize_type());
    const auto maybe_end_eid
        = solve_expr(fid, lctx, range_expr->expr.binary.rhs, context.usize_type());
    if (maybe_start_eid.empty() || maybe_end_eid.empty()) {
        return {};
    }
    const ExecId start_eid = maybe_start_eid.as_id();
    const ExecId end_eid = maybe_end_eid.as_id();
    const bool inclusive = range_expr->expr.binary.op->type == TOK_ELLIPSE_EQ;

    const auto is_compt_const = [this](ExecId eid) {
        return context.exec(eid).compt && context.exec(eid).holds<ExecConst>();
    };
    const bool compt_range = is_compt_const(start_eid) && is_compt_const(end_eid);
    if (compt_range
        && !check_compt_slice_range(context, compt_subscript_idx(context, start_eid),
                                    compt_subscript_idx(context, end_eid), inclusive, known_len,
                                    context.exec(start_eid).span, context.exec(end_eid).span)) {
        return {};
    }

    const Span span{context, fid, expr};
    if (compt_str && compt_range) {
        const usize end = compt_subscript_idx(context, end_eid);
        return fold_compt_str_slice(context, base_eid, compt_subscript_idx(context, start_eid),
                                    inclusive ? end + 1 : end, span);
    }
    const ExecId range_eid = context.emplace_exec(
        ExecRange{.start = start_eid, .end = end_eid, .inclusive = inclusive},
        Span{context, fid, range_expr}, compt_range);
    const TypeId slice_tid
        = is_str
              ? context.type_for_builtin(builtin_type::str)
              : context.emplace_type(TypeSlice{.inner = base_ty.try_inner().as_id()}, span, false);
    return emplace_slice(context, base_eid, range_eid, slice_tid, span);
}

OptId<ExecId> RuntimeSolver::handle_access(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                           access_op op, OptId<TypeId> maybe_into_tid) {
    assert(expr->type == AST_EXPR_BINARY);

    OptId<ExecId> maybe_lhs = solve_place(fid, lctx, expr->expr.binary.lhs);
    if (!maybe_lhs.has_value()) {
        return {}; // poisoned
    }
    if (const auto maybe_tid = infer_type_from_exec(maybe_lhs.as_id());
        maybe_tid && !context.type_is_copyable(maybe_tid.as_id())) {
        maybe_lhs = materialize(maybe_lhs.as_id(), expr->expr.binary.rhs->type == AST_EXPR_FN_CALL);
        if (!maybe_lhs.has_value()) {
            return {};
        }
    }
    ExecId lhs_eid = maybe_lhs.as_id();

    if (op == access_op::rarrow) {
        const auto maybe_lhs_tid = infer_type_from_exec(lhs_eid);
        if (maybe_lhs_tid.empty()) {
            return {};
        }
        bool ptr_viable{};
        bool void_ptr{};
        {
            const Type& ty = context.type(maybe_lhs_tid.as_id());
            if (ty.holds<TypePtr>()) {
                const Type& pointee = context.type(ty.as<TypePtr>().inner);
                void_ptr = pointee.holds<TypeBuiltin>()
                           && pointee.as<TypeBuiltin>().type == builtin_type::voidd;
                ptr_viable = !pointee.holds<TypeBuiltin>() || !void_ptr;
            }
        }
        const Span lhs_span = context.exec(lhs_eid).span;
        if (!ptr_viable) {
            context.emplace_diagnostic(
                lhs_span, diag_code::cannot_dereference_value_of_type, diag_type::error,
                DiagnosticTypeAfterMessage{.tid = maybe_lhs_tid.as_id()},
                DiagnosticSubCode{.sub_code = void_ptr
                                                  ? diag_code::void_pointers_cannot_be_dereferenced
                                                  : diag_code::value_is_not_a_pointer});
            return {};
        }
        op = access_op::dot;
        // pointee type carries its own mutability (top level ptr mut only means rebindable)
        lhs_eid = auto_deref_ref(
            context,
            context.emplace_exec(ExecDeref{.dereferenced = lhs_eid, .mut = false}, lhs_span),
            lhs_span);
    }

    const ast_expr_t* rhs_expr = expr->expr.binary.rhs;
    const Span rhs_span{context, fid, rhs_expr};

    auto matches_len_builtin = [this](token_ptr_slice_t id_slice) {
        return id_slice.len == 1
               && context.symbol_id(id_slice.start[0]) == context.symbol_id<"len">();
    };

    const Exec lhs_exec = context.exec(lhs_eid);

    if (lhs_exec.compt) {
        if (lhs_exec.is_list() && rhs_expr->type == AST_EXPR_ID
            && matches_len_builtin(rhs_expr->expr.id.slice)) {
            return context.emplace_compt_exec(ExecConst{lhs_exec.list_len()},
                                              Span{context, fid, expr});
        }

        if (lhs_exec.holds<ExecConst>() && lhs_exec.as<ExecConst>().holds<SymbolId>()
            && rhs_expr->type == AST_EXPR_ID && matches_len_builtin(rhs_expr->expr.id.slice)) {
            return context.emplace_compt_exec(
                ExecConst{context.usize_value(
                    context.symbol(lhs_exec.as<ExecConst>().as<SymbolId>()).size())},
                Span{context, fid, expr});
        }

        if (lhs_exec.holds<ExecUnionInit>() && rhs_expr->type == AST_EXPR_ID) {
            {
                const Def& union_def = context.def(
                    def_visitor.visit_as_transparent(lhs_exec.as<ExecUnionInit>().union_def_id));
                assert(union_def.holds<DefUnion>());
            }
            token_ptr_slice_t id_slice = rhs_expr->expr.id.slice;
            if (id_slice.len > 1) {
                context.emplace_diagnostic(rhs_span, diag_code::scoped_identifer_not_allowed_here,
                                           diag_type::error);
            }

            auto maybe_mem_var
                = context.look_up_variable(context.def(lhs_exec.as<ExecUnionInit>().union_def_id)
                                               .template as<DefUnion>()
                                               .scope,
                                           context.symbol_id(id_slice.start[0]));

            if (maybe_mem_var.empty()) {
                const Def& union_def = context.def(lhs_exec.as<ExecUnionInit>().union_def_id);
                Span spn{context, fid, id_slice};
                auto d0 = context.emplace_diagnostic_with_message_value(
                    spn, diag_code::does_not_name_a_field_of_union, diag_type::error,
                    DiagnosticSymbolAfterMessage{.sid = union_def.name});
                auto d1 = context.emplace_diagnostic_with_message_value(
                    union_def.span, diag_code::declared_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = union_def.name});
                context.link_diagnostic(d0, d1);
                return {};
            }

            const Def& union_def = context.def(lhs_exec.as<ExecUnionInit>().union_def_id);
            const Def& var_def = context.def(maybe_mem_var.as_id());
            if (var_def.member_idx != lhs_exec.as<ExecUnionInit>().active_member_idx) {
                const Def& curr_member = context.def(union_def.as<DefUnion>().ordered_members.get(
                    lhs_exec.as<ExecUnionInit>().active_member_idx));
                DiagLinker dlinker{context};
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    Span{context, fid, id_slice}, diag_code::compt_union_does_not_hold_field,
                    diag_type::error, DiagnosticSymbolAfterMessage{var_def.name}));
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    Span{context, fid, id_slice}, diag_code::compt_union_holds_field,
                    diag_type::note, DiagnosticSymbolAfterMessage{curr_member.name}));
                dlinker.link(context.emplace_diagnostic_with_message_value(
                    union_def.span, diag_code::declared_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = union_def.name}));
                return {};
            }

            const Exec& mem_exec = context.exec(lhs_exec.as<ExecUnionInit>().member_init);

            return context.emplace_compt_exec(mem_exec.value, Span{context, fid, expr});
        }
    }

    const auto maybe_lhs_tid = infer_type_from_exec(lhs_eid);
    if (maybe_lhs_tid.empty()) {
        return {};
    }
    const TypeId lhs_tid = maybe_lhs_tid.as_id();
    const Type lhs_ty = context.type(lhs_tid);

    const bool lhs_has_len
        = lhs_ty.holds<TypeSlice>() || lhs_ty.holds<TypeArr>()
          || (lhs_ty.holds<TypeBuiltin>() && lhs_ty.as<TypeBuiltin>().type == builtin_type::str);

    if (lhs_has_len && rhs_expr->type == AST_EXPR_FN_CALL
        && rhs_expr->expr.fn_call.left_expr->type == AST_EXPR_ID
        && matches_len_builtin(rhs_expr->expr.fn_call.left_expr->expr.id.slice)) {
        const auto sid = context.symbol_id<"len">();
        auto d0 = context.emplace_diagnostic_with_message_value(
            rhs_span, diag_code::tried_to_call_property, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = sid});
        auto d1 = context.emplace_diagnostic_with_message_value(
            rhs_span, diag_code::replace_with, diag_type::help,
            DiagnosticSymbolAfterMessage{.sid = sid});
        context.link_diagnostic(d0, d1);
        return {};
    }

    if (rhs_expr->type == AST_EXPR_FN_CALL) {
        return solve_fn_call_impl(*this, fid, lctx.scope, lctx.map, rhs_expr, lhs_eid,
                                  maybe_into_tid);
    }

    if (lhs_has_len && rhs_expr->type == AST_EXPR_ID
        && matches_len_builtin(rhs_expr->expr.id.slice)) {
        if (lhs_ty.holds<TypeArr>()) {
            const size_t size = lhs_ty.as<TypeArr>().canonical_size;
            return context.emplace_compt_exec(ExecConst{context.usize_value(size)},
                                              Span{context, fid, expr});
        }
        return context.emplace_exec(ExecBuiltinAccess{.from = lhs_eid,
                                                      .kind = lhs_ty.holds<TypeSlice>()
                                                                  ? builtin_access::slice_len
                                                                  : builtin_access::str_len},
                                    Span{context, fid, expr});
    }

    if (lhs_ty.holds<TypeUnion>() && rhs_expr->type == AST_EXPR_ID) {
        const DefId union_did = def_visitor.visit_as_independent(lhs_ty.as<TypeUnion>().def_id);
        if (!context.def(union_did).holds<DefUnion>()) {
            return {};
        }
        token_ptr_slice_t id_slice = rhs_expr->expr.id.slice;
        if (id_slice.len > 1) {
            context.emplace_diagnostic(rhs_span, diag_code::scoped_identifer_not_allowed_here,
                                       diag_type::error);
        }
        const auto maybe_mem_var = context.look_up_variable(
            context.def(union_did).as<DefUnion>().scope, context.symbol_id(id_slice.start[0]));
        if (maybe_mem_var.empty()) {
            const Def& union_def = context.def(union_did);
            auto d0 = context.emplace_diagnostic_with_message_value(
                Span{context, fid, id_slice}, diag_code::does_not_name_a_field_of_union,
                diag_type::error, DiagnosticSymbolAfterMessage{.sid = union_def.name});
            auto d1 = context.emplace_diagnostic_with_message_value(
                union_def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = union_def.name});
            context.link_diagnostic(d0, d1);
            return {};
        }
        if (!context.def(maybe_mem_var.as_id()).holds<DefVariable>()) {
            return {};
        }
        return auto_deref_member_access(context, lhs_eid, maybe_mem_var.as_id(),
                                        Span{context, fid, expr});
    }

    if (!lhs_ty.holds<TypeStruct>()) {
        auto d0
            = context.emplace_diagnostic(Span{context, fid, expr->expr.binary.op},
                                         diag_code::cannot_access_a_member_value, diag_type::error);
        auto d1 = context.emplace_diagnostic(
            lhs_exec.span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = lhs_tid},
            DiagnosticSubCode{.sub_code = diag_code::not_a_struct});
        context.link_diagnostic(d0, d1);
        return {};
    }

    const DefId struct_did = def_visitor.visit_as_independent(lhs_ty.as<TypeStruct>().def_id);
    if (!context.def(struct_did).holds<DefStruct>()) {
        return {};
    }

    if (rhs_expr->type == AST_EXPR_ID) {
        token_ptr_slice_t id_slice = rhs_expr->expr.id.slice;
        if (id_slice.len > 1) {
            context.emplace_diagnostic(rhs_span, diag_code::scoped_identifer_not_allowed_here,
                                       diag_type::error);
        }

        const auto maybe_mem_var = context.look_up_member_var_guarding_hid(
            struct_did, context.symbol_id(id_slice.start[0]), rhs_span, lctx.scope);
        if (maybe_mem_var.empty()) {
            return {}; // poisoned
        }

        if (lhs_exec.compt && lhs_exec.holds<ExecStructInit>()) {
            const HirSize idx = context.def(maybe_mem_var.as_id()).member_idx;
            const Exec& mem_exec
                = context.exec(lhs_exec.as<ExecStructInit>().member_inits.get(idx));
            return context.emplace_compt_exec(mem_exec.value, Span{context, fid, expr});
        }

        return auto_deref_member_access(context, lhs_eid, maybe_mem_var.as_id(),
                                        Span{context, fid, expr});
    }

    const auto prior_diag_cnt = context.diagnostic_count();

    // try a member index look-up: foo.0, foo.1, etc
    const auto maybe_rhs = ComptExprSolver{def_visitor}.solve_builtin_compt_expr(
        fid, lctx.scope, rhs_expr, builtin_type::u32);

    if (maybe_rhs.has_value()) {
        const std::optional<HirSize> maybe_mem_idx
            = context.try_member_index(struct_did, maybe_rhs.as_id());
        if (maybe_mem_idx.has_value()) {
            if (lhs_exec.compt && lhs_exec.holds<ExecStructInit>()) {
                const Exec& mem_exec = context.exec(
                    lhs_exec.as<ExecStructInit>().member_inits.get(maybe_mem_idx.value()));
                return context.emplace_compt_exec(mem_exec.value, Span{context, fid, expr});
            }
            const DefId member_did = context.def_id(
                context.def(struct_did).as<DefStruct>().ordered_members.get(maybe_mem_idx.value()));
            if (!context.def(member_did).holds<DefVariable>()) {
                return {};
            }
            return auto_deref_member_access(context, lhs_eid, member_did, Span{context, fid, expr});
        }
    }

    // force link this if diagnostics were just emitted
    if (context.diagnostic_count() > prior_diag_cnt) {
        context.force_link_diagnostic(context.emplace_diagnostic(
            rhs_span, diag_code::value_does_not_refer_to_a_member, diag_type::note));
    } else {
        context.emplace_diagnostic(rhs_span, diag_code::value_does_not_refer_to_a_member,
                                   diag_type::error);
    }

    return {};
}

void RuntimeSolver::diag_not_yet_implemented(Span span) {
    context.emplace_diagnostic(span, diag_code::not_yet_implemented_in_a_runtime_context,
                               diag_type::error);
}

DiagRange RuntimeSolver::warn_short_circuit(FileId fid, const ast_expr_t* expr, bool always) {
    DiagLinker dl{context};
    dl.link(context.emplace_diagnostic_with_message_value(
        Span{context, fid, expr}, diag_code::expression_always_evaluates_to, diag_type::warning,
        DiagnosticSymbolAfterMessage{.sid = always ? context.symbol_id<"true">()
                                                   : context.symbol_id<"false">()}));
    dl.link(context.emplace_diagnostic(Span{context, fid, expr->expr.binary.rhs},
                                       diag_code::right_hand_side_is_never_evaluated,
                                       diag_type::note));
    return dl.range();
}

std::optional<DiagRange> RuntimeSolver::try_warn_suspicious_assignment_in_cond(ExecId eid) {
    const Exec& e = context.exec(eid);
    if (e.holds<ExecAssignment>()) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(e.span, diag_code::suspicious_assignment_in_condition,
                                           diag_type::warning));
        const Exec& lhs = context.exec(e.as<ExecAssignment>().lhs);
        const Exec& rhs = context.exec(e.as<ExecAssignment>().rhs);
        std::string str{lhs.span.as_sv(context)};
        str += " == ";
        str += rhs.span.as_sv(context);
        const SymbolId sid = context.symbol_id(str);
        dl.link(context.emplace_diagnostic_with_message_value(
            e.span, diag_code::replace_with, diag_type::help,
            DiagnosticSymbolAfterMessage{.sid = sid}));
        return dl.range();
    }
    return {};
}

OptId<ExecId> RuntimeSolver::handle_arithmetic_logical_or_bool_binary(FileId fid, LexicalCtx lctx,
                                                                      const ast_expr_t* expr,
                                                                      binary_op op) {
    assert(expr->type == AST_EXPR_BINARY);

    bool cooked = false;

    OptId<ExecId> lhs = solve_expr(fid, lctx, expr->expr.binary.lhs);
    if (!lhs.has_value()) {
        cooked = true;
    }

    if (lhs.has_value() && (op == binary_op::bool_or || op == binary_op::bool_and)) {
        const Exec& lhs_exec = context.exec(lhs.as_id());
        if (lhs_exec.holds<ExecConst>()) {
            const std::optional<ExecConst> econst
                = lhs_exec.as<ExecConst>().try_safe_convert_to(builtin_type::boolean);
            if (econst.has_value()) {
                const bool bval = econst.value().as<bool>();
                // false && ____ => always false
                if ((op == binary_op::bool_and) && !bval) {
                    warn_short_circuit(fid, expr, false);
                    const auto _ = solve_expr(fid, lctx, expr->expr.binary.rhs);
                    return context.emplace_compt_exec(ExecConst{false}, Span{context, fid, expr});
                }
                // true || ____ => always true
                if ((op == binary_op::bool_or) && bval) {
                    warn_short_circuit(fid, expr, true);
                    const auto _ = solve_expr(fid, lctx, expr->expr.binary.rhs);
                    return context.emplace_compt_exec(ExecConst{true}, Span{context, fid, expr});
                }
            }
        }
    }

    const bool short_circuits = op == binary_op::bool_or || op == binary_op::bool_and;
    conditional_depth += short_circuits;
    OptId<ExecId> rhs = solve_expr(fid, lctx, expr->expr.binary.rhs);
    conditional_depth -= short_circuits;
    if (!rhs.has_value()) {
        cooked = true;
    }
    if (cooked) {
        return std::nullopt; // already poisoned
    }

    if (context.exec(lhs.as_id()).compt && context.exec(rhs.as_id()).compt) {
        lhs = literal_range_start_as_end(context, expr, op, lhs.as_id(), rhs.as_id());
        return ComptExprSolver{def_visitor}.solve_binary_compt_exec(lhs.as_id(), op, rhs.as_id(),
                                                                    Span{context, fid, expr});
    }

    return solve_binary_exec(lhs.as_id(), op, rhs.as_id(), Span{context, fid, expr});
}

OptId<ExecId> RuntimeSolver::scale_ptr_offset(TypeId ptr_tid, ExecId offset_eid) {
    const LayoutSize width
        = context.layout_for_type(context.type(ptr_tid).as<TypePtr>().inner).width;
    if (width == 1) {
        return offset_eid;
    }
    const Span span = context.exec(offset_eid).span;
    const ExecId width_eid
        = context.emplace_compt_exec(ExecConst{context.usize_value(width)}, span);
    if (context.exec(offset_eid).compt) {
        return ComptExprSolver{def_visitor}.solve_binary_compt_exec(offset_eid, binary_op::multiply,
                                                                    width_eid, span);
    }
    return context.emplace_exec(
        ExecBinary{.lhs = offset_eid, .rhs = width_eid, .op = binary_op::multiply}, span);
}

bool RuntimeSolver::guard_compt_rhs_operand(builtin_type lhs_bt, binary_op op, ExecId rhs_eid) {
    const Exec& rhs = context.exec(rhs_eid);
    if (!rhs.compt || !rhs.holds<ExecConst>()) {
        return false;
    }
    const ExecConst rhs_val = rhs.as<ExecConst>();
    const bool integral = builtin_type_has_binary_op(lhs_bt, binary_op::bit_and);

    if ((op == binary_op::divide || op == binary_op::modulo) && integral && rhs_val.equals_zero()) {
        context.emplace_diagnostic(rhs.span, diag_code::dividing_by_zero, diag_type::error);
        return true;
    }

    if (op == binary_op::left_bitshift || op == binary_op::right_shift) {
        const HirSize bits = context.layout_for_type(context.type_for_builtin(lhs_bt)).width * 8;
        const auto maybe_amount = rhs_val.try_safe_convert_to(builtin_type::i64);
        if (!maybe_amount.has_value() || maybe_amount.value().as<int64_t>() < 0
            || std::cmp_greater_equal(maybe_amount.value().as<int64_t>(), bits)) {
            context.emplace_diagnostic_with_message_value(
                rhs.span, diag_code::shift_amount_out_of_range_at_compt_is_illegal_for_type,
                diag_type::error,
                DiagnosticSymbolAfterMessage{.sid
                                             = context.symbol_id(builtin_type_to_cstr(lhs_bt))});
            return true;
        }
    }
    return false;
}

[[nodiscard]] static bool type_may_contain_float(Context& context, TypeId tid) {
    const Type& ty = context.type(tid);
    const auto members_may_contain_float = [&context](auto mems) {
        for (auto didx = mems.begin(); didx != mems.end(); ++didx) {
            const auto& def = context.def(didx);
            if (def.template holds<DefVariable>()
                && type_may_contain_float(context, def.template as<DefVariable>().type_id)) {
                return true;
            }
        }
        return false;
    };
    return ty.visit(Ovld{
        [](const TypeBuiltin& t) -> bool {
            return t.type == builtin_type::f32 || t.type == builtin_type::f64;
        },
        [&context, &members_may_contain_float](const TypeStruct& t) -> bool {
            return t.gen_args_slice.has_value()
                   || members_may_contain_float(context.ordered_defs_for(t.def_id));
        },
        [&context, &members_may_contain_float](const TypeVariant& t) -> bool {
            if (t.generic || t.gen_args_slice.has_value()) {
                return true;
            }
            const auto fields = context.ordered_defs_for(t.def_id);
            for (auto field_didx = fields.begin(); field_didx != fields.end(); ++field_didx) {
                const auto& field = context.def(field_didx);
                if (field.holds<DefVariantField>()
                    && members_may_contain_float(field.as<DefVariantField>().members)) {
                    return true;
                }
            }
            return false;
        },
        [&context, &members_may_contain_float](const TypeUnion& t) -> bool {
            return members_may_contain_float(context.ordered_defs_for(t.def_id));
        },
        [&context](const TypeDeftype& t) -> bool {
            return type_may_contain_float(context, t.true_type);
        },
        [&context](const TypeArr& t) -> bool { return type_may_contain_float(context, t.inner); },
        [&context](const TypeRef& t) -> bool { return type_may_contain_float(context, t.inner); },
        [&context](const TypeSlice& t) -> bool { return type_may_contain_float(context, t.inner); },
        [](const TypePtr&) -> bool { return false; },
        [](const TypeFnPtr&) -> bool { return false; },
        [](const TypeVar&) -> bool { return true; },
    });
}

OptId<ExecId> RuntimeSolver::solve_binary_exec(ExecId lhs_eid, binary_op op, ExecId rhs_eid,
                                               Span span) {
    const bool is_bool_conj = op == binary_op::bool_and || op == binary_op::bool_or;
    const bool is_range = op == binary_op::range_exclusive || op == binary_op::range_inclusive;

    const auto try_coerce_compt = [this](ExecId eid, TypeId target_tid) -> ExecId {
        const Exec& exec = context.exec(eid);
        const Type& target = context.type(target_tid);
        if (!exec.compt || !exec.holds<ExecConst>() || !target.holds<TypeBuiltin>()) {
            return eid;
        }
        const auto maybe_converted
            = exec.as<ExecConst>().try_safe_convert_to(target.as<TypeBuiltin>().type);
        if (!maybe_converted.has_value()) {
            return eid;
        }
        return context.emplace_compt_exec(maybe_converted.value(), exec.span);
    };

    {
        const auto maybe_lhs_tid = infer_type_from_exec(lhs_eid);
        const auto maybe_rhs_tid = infer_type_from_exec(rhs_eid);
        if (maybe_lhs_tid.empty() || maybe_rhs_tid.empty()) {
            return {};
        }
        if (is_bool_conj) {
            const TypeId bool_tid = context.type_for_builtin(builtin_type::boolean);
            lhs_eid = try_coerce_compt(lhs_eid, bool_tid);
            rhs_eid = try_coerce_compt(rhs_eid, bool_tid);
        } else if (context.exec(lhs_eid).compt) {
            lhs_eid = try_coerce_compt(lhs_eid, maybe_rhs_tid.as_id());
        } else if (context.exec(rhs_eid).compt) {
            rhs_eid = try_coerce_compt(rhs_eid, maybe_lhs_tid.as_id());
        }
    }

    const auto maybe_lhs_tid = infer_type_from_exec(lhs_eid);
    const auto maybe_rhs_tid = infer_type_from_exec(rhs_eid);
    if (maybe_lhs_tid.empty() || maybe_rhs_tid.empty()) {
        return {};
    }
    const TypeId lhs_tid = maybe_lhs_tid.as_id();
    const TypeId rhs_tid = maybe_rhs_tid.as_id();
    const Type lhs_ty = context.type(lhs_tid);
    const Type rhs_ty = context.type(rhs_tid);

    const auto link_cast_help = [this](DiagLinker& dl, ExecId eid, TypeId target_tid) {
        if (!context.exec(eid).compt) {
            dl.link(context.emplace_diagnostic_with_message_value(
                context.exec(eid).span, diag_code::add_an_explicit_cast_to, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = target_tid}));
            std::string str{'('};
            str += context.exec(eid).span.as_sv(context);
            str += " as ";
            str += type_to_string(context, target_tid);
            str += ')';
            dl.link(context.emplace_diagnostic_with_message_value(
                context.exec(eid).span, diag_code::replace_with, diag_type::help,
                DiagnosticSymbolAfterMessage{.sid = context.symbol_id(str)}));
        }
    };

    const auto is_always_true_or_always_false_bool_eq_neq = [this, lhs_eid, rhs_eid, op, lhs_tid] {
        if (bin_op_is_eq_neq(op) && !type_may_contain_float(context, lhs_tid)) {
            const bool neither_has_side_effect = !exec_may_have_side_effects(context, lhs_eid)
                                                 && !exec_may_have_side_effects(context, rhs_eid);
            const bool both_sides_equivalent
                = explicitly_equivalent_exec(context, lhs_eid, rhs_eid);
            return neither_has_side_effect && both_sides_equivalent;
        }
        return false;
    };

    const auto warn_and_emplace_always_true_or_always_false_bool_eq_neq = [this, op, &span] {
        const bool always_true = op == binary_op::bool_equal;
        context.emplace_diagnostic_with_message_value(
            span, diag_code::expression_always_evaluates_to, diag_type::warning,
            DiagnosticSymbolAfterMessage{.sid = always_true ? context.symbol_id<"true">()
                                                            : context.symbol_id<"false">()});
        return context.emplace_compt_exec(ExecComptConstant{always_true}, span);
    };

    if (is_bool_conj) {
        bool cooked = false;
        for (const auto& [eid, ty] : {std::pair{lhs_eid, lhs_ty}, std::pair{rhs_eid, rhs_ty}}) {
            if (!is_builtin(ty, builtin_type::boolean)) {
                context.emplace_diagnostic_with_message_value(
                    context.exec(eid).span, diag_code::value_is_not_contextually_convertible_to,
                    diag_type::error,
                    DiagnosticTypeAfterMessage{.tid
                                               = context.type_for_builtin(builtin_type::boolean)});
                cooked = true;
            }
        }
        if (cooked) {
            return {};
        }
        return context.emplace_exec(ExecBinary{.lhs = lhs_eid, .rhs = rhs_eid, .op = op}, span);
    }

    const auto diag_op_not_viable = [&]() {
        context.emplace_diagnostic_with_message_value(
            span, diag_code::incompatible_types_for_binary_operator_colon, diag_type::error,
            DiagnosticTypeAndTypeForBinaryOp{.lhs_tid = lhs_tid, .rhs_tid = rhs_tid, .op = op});
    };

    // element distance, as isize
    if (op == binary_op::minus && lhs_ty.holds<TypePtr>() && rhs_ty.holds<TypePtr>()) {
        const TypeId pointee_tid = lhs_ty.as<TypePtr>().inner;
        if (is_builtin(context.type(pointee_tid), builtin_type::voidd)
            || !context.equivalent_type(context.with_mut(pointee_tid, false),
                                        context.with_mut(rhs_ty.as<TypePtr>().inner, false))) {
            diag_op_not_viable();
            return {};
        }
        const LayoutSize width = context.layout_for_type(pointee_tid).width;
        if (width == 0) {
            diag_op_not_viable();
            return {};
        }
        const TypeId isize_tid = context.isize_type();
        const ExecId byte_diff = context.emplace_exec(
            ExecBinary{.lhs = context.emplace_exec(
                           ExecCast{.exec = lhs_eid, .target_tid = isize_tid}, span),
                       .rhs = context.emplace_exec(
                           ExecCast{.exec = rhs_eid, .target_tid = isize_tid}, span),
                       .op = binary_op::minus},
            span);
        if (width == 1) {
            return byte_diff;
        }
        const ExecId width_eid = context.emplace_compt_exec(
            ExecConst{context.pointer_size_bytes() == 8
                          ? ConstantValue{static_cast<int64_t>(width)}
                          : ConstantValue{static_cast<int32_t>(width)}},
            span);
        return context.emplace_exec(
            ExecBinary{.lhs = byte_diff, .rhs = width_eid, .op = binary_op::divide}, span);
    }

    if ((op == binary_op::plus || op == binary_op::minus) && lhs_ty.holds<TypePtr>()) {
        const Type& pointee = context.type(lhs_ty.as<TypePtr>().inner);
        if (is_builtin(pointee, builtin_type::voidd)) {
            diag_op_not_viable();
            return {};
        }
        const TypeId usize_tid = context.usize_type();
        rhs_eid = try_coerce_compt(rhs_eid, usize_tid);
        const auto maybe_offset_tid = infer_type_from_exec(rhs_eid);
        if (maybe_offset_tid.empty()) {
            return {};
        }
        const Type& offset_ty = context.type(maybe_offset_tid.as_id());
        if (!is_builtin(offset_ty, context.builtin_usize_type())) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic_with_message_value(
                span, diag_code::incompatible_types_for_binary_expression, diag_type::error,
                DiagnosticTypeAndType{.lhs_tid = lhs_tid, .rhs_tid = maybe_offset_tid.as_id()}));
            if (offset_ty.holds<TypeBuiltin>()
                && builtin_type_has_binary_op(offset_ty.as<TypeBuiltin>().type,
                                              binary_op::bit_and)) {
                link_cast_help(dl, rhs_eid, usize_tid);
            }
            return {};
        }
        const auto maybe_scaled_eid = scale_ptr_offset(lhs_tid, rhs_eid);
        if (maybe_scaled_eid.empty()) {
            return {};
        }
        return context.emplace_exec(
            ExecBinary{.lhs = lhs_eid, .rhs = maybe_scaled_eid.as_id(), .op = op}, span);
    }

    if (bin_op_is_eq_neq(op) && (lhs_ty.holds<TypePtr>() || rhs_ty.holds<TypePtr>())) {
        const bool viable
            = (lhs_ty.holds<TypePtr>() && rhs_ty.holds<TypePtr>()
               && context.equivalent_type(lhs_ty.as<TypePtr>().inner, rhs_ty.as<TypePtr>().inner))
              || (lhs_ty.holds<TypePtr>() && is_builtin(rhs_ty, builtin_type::nullpointer))
              || (rhs_ty.holds<TypePtr>() && is_builtin(lhs_ty, builtin_type::nullpointer));
        if (!viable) {
            diag_op_not_viable();
            return {};
        }
        if (is_always_true_or_always_false_bool_eq_neq()) {
            return warn_and_emplace_always_true_or_always_false_bool_eq_neq();
        }

        return context.emplace_exec(ExecBinary{.lhs = lhs_eid, .rhs = rhs_eid, .op = op}, span);
    }

    if (!lhs_ty.holds<TypeBuiltin>() || !rhs_ty.holds<TypeBuiltin>()) {
        const bool runtime_aggregate
            = (!context.exec(lhs_eid).compt || !context.exec(rhs_eid).compt)
              && (lhs_ty.holds_any_of<TypeStruct, TypeUnion, TypeVariant, TypeArr>()
                  || rhs_ty.holds_any_of<TypeStruct, TypeUnion, TypeVariant, TypeArr>());
        if (bin_op_is_eq_neq(op) && !runtime_aggregate
            && (context.assignable_from_type_to(rhs_tid, lhs_tid)
                || context.assignable_from_type_to(lhs_tid, rhs_tid))) {
            if (is_always_true_or_always_false_bool_eq_neq()) {
                return warn_and_emplace_always_true_or_always_false_bool_eq_neq();
            }
            return context.emplace_exec(ExecBinary{.lhs = lhs_eid, .rhs = rhs_eid, .op = op}, span);
        }
        diag_op_not_viable();
        return {};
    }

    const builtin_type lhs_bt = lhs_ty.as<TypeBuiltin>().type;
    const builtin_type rhs_bt = rhs_ty.as<TypeBuiltin>().type;

    if (lhs_bt != rhs_bt) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::incompatible_types_for_binary_expression, diag_type::error,
            DiagnosticTypeAndType{.lhs_tid = lhs_tid, .rhs_tid = rhs_tid}));
        link_cast_help(dl, rhs_eid, context.type_for_builtin(lhs_bt));
        return {};
    }

    if (!builtin_type_has_binary_op(lhs_bt, op)
        || (lhs_bt == builtin_type::str && op == binary_op::plus)) {
        diag_op_not_viable();
        return {};
    }

    if (guard_compt_rhs_operand(lhs_bt, op, rhs_eid)) {
        return {};
    }

    if (is_range) {
        return context.emplace_exec(ExecRange{.start = lhs_eid,
                                              .end = rhs_eid,
                                              .inclusive = op == binary_op::range_inclusive},
                                    span);
    }

    if (is_always_true_or_always_false_bool_eq_neq()) {
        return warn_and_emplace_always_true_or_always_false_bool_eq_neq();
    }

    return context.emplace_exec(ExecBinary{.lhs = lhs_eid, .rhs = rhs_eid, .op = op}, span);
}

RuntimeSolver::~RuntimeSolver() {
    for (const Owned& o : owned) {
        if (o.init) {
            context.set_reserved_exec_value(o.init.as_id(),
                                            ExecAssignment{.lhs = o.lhs, .rhs = o.rhs});
        }
    }
}

void RuntimeSolver::set_params(IdSlice<DefId> params) {
    this->params = params;
    for (const auto didx : params) {
        const DefId did = context.def_id(didx);
        live_defs.push_back(did);
        if (!context.type_is_copyable(context.def(did).as<DefVariable>().type_id)) {
            push_owned(Owned{.did = did, .init = {}, .lhs = {}, .rhs = {}, .flag = {}});
        }
    }
}

ExecId RuntimeSolver::finish_fn_body(ExecId body_eid, LexicalCtx lctx) {
    const Span span = context.exec(body_eid).span;
    InProgressBlock block{};
    llvm::SmallVector<DefId> param_dids{};
    for (const auto didx : params) {
        const DefId did = context.def_id(didx);
        param_dids.push_back(did);
        if (const Owned* o = find_owned(did); o && o->flag) {
            block.push_back_exec(set_flag(o->flag.as_id(), true, span));
        }
    }
    block.push_back_exec(body_eid);
    if (!definitely_diverges(context, body_eid)) {
        push_drops(block, param_dids, lctx.map, span);
    }
    return block.execs.size() == 1 ? body_eid : emplace_block_exec(block, lctx, span);
}

ExecId RuntimeSolver::finish_fn_expr_body(ExecId value_eid, LexicalCtx lctx, Span span) {
    InProgressBlock block{};
    push_return(block, lctx, value_eid, span);
    return finish_fn_body(emplace_block_exec(block, lctx, span), lctx);
}

ExecId RuntimeSolver::push_return(InProgressBlock& block, LexicalCtx lctx, OptId<ExecId> value,
                                  Span span) {
    if (value.has_value() && return_tid.empty()) {
        block.push_back_exec(value.as_id());
        value = {};
    }
    const ExecId eid = context.emplace_exec(
        ExecReturn{.return_value = push_exit_drops(block, lctx, 0, value, span)}, span);
    block.push_back_exec(eid);
    return eid;
}

ExecId RuntimeSolver::emplace_block_exec(InProgressBlock& block, LexicalCtx lctx, Span span) {
    for (const DefId did : block.defs) {
        if (Owned* o = find_owned(did); o && o->init) {
            context.set_reserved_exec_value(
                o->init.as_id(),
                ExecAssignment{.lhs = o->lhs, .rhs = o->rhs, .drop_flag = o->flag});
            o->init = {};
        }
    }
    if (block.execs.empty() || !definitely_diverges(context, block.execs.back())) {
        push_drops(block, block.defs, lctx.map, span);
    }
    for (const DefId did : block.defs) {
        if (const auto it = std::find(live_defs.rbegin(), live_defs.rend(), did);
            it != live_defs.rend()) {
            live_defs.erase(std::next(it).base());
        }
    }
    return context.emplace_exec(
        ExecBlock{context.emplace_block(Block{.execs = context.freeze_id_vec(block.execs),
                                              .defs = context.freeze_id_vec(block.defs),
                                              .lctx = lctx})},
        span);
}

void RuntimeSolver::push_local(InProgressBlock& block, DefId did) {
    block.defs.push_back(did);
    live_defs.push_back(did);
}

ExecId RuntimeSolver::emplace_init(DefId did, ExecId lhs, ExecId rhs, Span span) {
    if (context.type_is_copyable(context.def(did).as<DefVariable>().type_id)) {
        return context.emplace_exec(ExecAssignment{.lhs = lhs, .rhs = rhs}, span);
    }
    const ExecId eid = context.reserve_exec(span);
    push_owned(Owned{.did = did, .init = eid, .lhs = lhs, .rhs = rhs, .flag = {}});
    return eid;
}

void RuntimeSolver::push_owned(Owned o) {
    owned.push_back(o);
    owned_idx.insert(o.did, CountId{static_cast<HirSize>(owned.size())});
}

RuntimeSolver::Owned* RuntimeSolver::find_owned(DefId did) {
    const auto idx = owned_idx.at(did);
    return idx ? &owned[idx.as_id().raw() - 1] : nullptr;
}

OptId<DefId> RuntimeSolver::drop_flag_for(DefId did) {
    Owned* o = find_owned(did);
    if (!o) {
        return {};
    }
    if (o->flag.empty()) {
        const Span span = context.def(did).span;
        o->flag = context.register_def(
            context.symbol_id(std::string{context.symbol(context.def(did).name)} + " drop flag"),
            false, false, 0, span, nullptr,
            DefVariable{.type_id = context.emplace_type(
                            context.type(context.type_for_builtin(builtin_type::boolean)).value,
                            span, true)});
        context.promote_mention_state_of(o->flag.as_id(), Def::mention_state::used_and_mutated);
        locals.push_back(o->flag.as_id());
    }
    return o->flag;
}

OptId<ExecId> RuntimeSolver::drop_place(ExecId place, TypeId tid, Span span) {
    const auto glue = context.drop_glue_for(tid);
    if (!glue) {
        return {};
    }
    return context.emplace_exec(
        ExecFnCall{.callee = emplace_fn_ptr_exec(context, glue.as_id(), span),
                   .args = context.freeze_id_vec(
                       {context.emplace_exec(ExecBorrow{.borrowee = place, .mut = true}, span)})},
        span);
}

ExecId RuntimeSolver::set_flag(DefId flag, bool value, Span span) {
    return context.emplace_exec(
        ExecAssignment{.lhs = context.emplace_exec(
                           ExecVariable{.def_id = flag,
                                        .type_id = context.def(flag).as<DefVariable>().type_id},
                           span),
                       .rhs = context.emplace_compt_exec(ExecConst{ConstantValue{value}}, span)},
        span);
}

void RuntimeSolver::push_flag_resets(InProgressBlock& block, size_t depth, Span span) {
    for (const DefId did : llvm::ArrayRef<DefId>{stmt_temps}.drop_front(depth)) {
        if (const Owned* o = find_owned(did); o->conditional) {
            block.push_back_exec(set_flag(o->flag.as_id(), false, span));
        }
    }
}

OptId<ExecId> RuntimeSolver::wrap_temps(LexicalCtx lctx, size_t depth, OptId<ExecId> maybe_eid) {
    if (maybe_eid.empty() || stmt_temps.size() == depth) {
        return maybe_eid;
    }
    const Span span = context.exec(maybe_eid.as_id()).span;
    InProgressBlock block{};
    push_flag_resets(block, depth, span);
    block.push_back_exec(maybe_eid.as_id());
    finish_stmt_temps(block, lctx, depth, {});
    return emplace_block_exec(block, lctx, span);
}

OptId<ExecId> RuntimeSolver::drop_exec(DefId did, MoveMapId map, Span span) {
    const auto maybe_var = context.def(did).try_as<DefVariable>();
    if (!maybe_var || context.def(did).compt || context.def(did).statik) {
        return {};
    }
    const TypeId tid = maybe_var.value().type_id;
    // a skipped operand may yet move this, or be this
    const auto group = std::find_if(skipped.rbegin(), skipped.rend(),
                                    std::mem_fn(&SkippedOperands::solving_later_ones));
    const bool deferred
        = group != skipped.rend() && context.moved(map, did).empty()
          && (!context.type_is_copyable(tid)
              || llvm::any_of(skipped, [did](const SkippedOperands& g) {
                     return llvm::is_contained(llvm::make_second_range(g.operands), did);
                 }));
    const auto maybe_call
        = deferred
              ? OptId<ExecId>{context.reserve_exec(span)}
              : drop_place(context.emplace_exec(ExecVariable{.def_id = did, .type_id = tid}, span),
                           tid, span);
    if (!maybe_call) {
        return {};
    }
    context.promote_mention_state_of(did, Def::mention_state::used);
    const ExecId call = maybe_call.as_id();
    Owned* o = find_owned(did);
    if (o) {
        o->dropped = true;
    }
    if (deferred) {
        group->drops.push_back(DeferredDrop{.reserved = call, .did = did, .span = span});
        return call;
    }
    if (context.moved(map, did).empty() && (!o || !o->conditional)) {
        return call;
    }
    const auto flag = drop_flag_for(did);
    if (!flag) {
        return {};
    }
    InProgressBlock then_block{};
    then_block.push_back_exec(call);
    return context.emplace_exec(
        ExecBranch{.condition = context.emplace_exec(
                       ExecVariable{.def_id = flag.as_id(),
                                    .type_id = context.def(flag.as_id()).as<DefVariable>().type_id},
                       span),
                   .then_block = emplace_block_exec(
                       then_block, LexicalCtx{.scope = context.root_scope(), .map = map}, span),
                   .else_block = {}},
        span);
}

void RuntimeSolver::push_drops(InProgressBlock& block, llvm::ArrayRef<DefId> defs, MoveMapId map,
                               Span span) {
    for (const DefId did : llvm::reverse(defs)) {
        if (const auto eid = drop_exec(did, map, span)) {
            block.push_back_exec(eid.as_id());
        }
    }
}

OptId<ExecId> RuntimeSolver::push_exit_drops(InProgressBlock& block, LexicalCtx lctx, HirSize depth,
                                             OptId<ExecId> value, Span span) {
    InProgressBlock drops{};
    push_drops(drops, llvm::ArrayRef<DefId>{live_defs}.drop_front(depth), lctx.map, span);
    if (drops.execs.empty()) {
        return value;
    }
    if (value && !context.exec(value.as_id()).compt) {
        const auto maybe_tid = infer_type_from_exec(value.as_id());
        if (maybe_tid) {
            const DefId tmp_did
                = context.register_def(context.symbol_id<"exit value">(), false, false, 0, span,
                                       nullptr, DefVariable{.type_id = maybe_tid.as_id()});
            context.promote_mention_state_of(tmp_did, Def::mention_state::used_and_mutated);
            locals.push_back(tmp_did);
            const auto tmp_var = [&] {
                return context.emplace_exec(
                    ExecVariable{.def_id = tmp_did, .type_id = maybe_tid.as_id()}, span);
            };
            block.push_back_exec(
                context.emplace_exec(ExecAssignment{.lhs = tmp_var(), .rhs = value.as_id()}, span));
            value = tmp_var();
        }
    }
    block.execs.append(drops.execs);
    return value;
}

DefId RuntimeSolver::emplace_hidden_local(InProgressBlock& block, SymbolId name, TypeId tid,
                                          Span span, OptId<ExecId> maybe_init_eid) {
    const DefId did
        = context.register_def(name, false, false, 0, span, nullptr, DefVariable{.type_id = tid});
    context.promote_mention_state_of(did, Def::mention_state::used);
    locals.push_back(did);
    push_local(block, did);
    if (maybe_init_eid.has_value()) {
        block.push_back_exec(emplace_init(did,
                                          context.mark_as_mutated(context.emplace_exec(
                                              ExecVariable{.def_id = did, .type_id = tid}, span)),
                                          maybe_init_eid.as_id(), span));
    }
    return did;
}

void RuntimeSolver::diag_not_iterable(Span span, OptId<TypeId> maybe_tid, diag_code help) {
    DiagLinker dl{context};
    dl.link(context.emplace_diagnostic(span, diag_code::value_is_not_iterable, diag_type::error));
    if (maybe_tid.has_value()) {
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::value_is_of_type, diag_type::note,
            DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()}));
    }
    dl.link(context.emplace_diagnostic(span, help, diag_type::help));
}

bool RuntimeSolver::bind_for_each_var(FileId fid, LexicalCtx body_lctx, InProgressBlock& prelude,
                                      const ast_param_t* param, ExecId elem_eid, for_each_src src,
                                      ExecId iterable_eid) {
    const auto maybe_written_tid = resolve_type(fid, body_lctx, param->type);
    if (maybe_written_tid.empty()) {
        return false;
    }
    const auto maybe_elem_tid = infer_type_from_exec(elem_eid);
    if (maybe_elem_tid.empty()) {
        return false;
    }
    const TypeId written_tid = maybe_written_tid.as_id();
    const TypeId elem_tid = maybe_elem_tid.as_id();
    const Type& written_ty = context.type(written_tid);
    const SymbolId name = context.symbol_id(param->name);
    const Span span{context, fid, param->first, param->last};
    const bool by_ref = src != for_each_src::range && written_ty.holds<TypeRef>()
                        && !context.type(elem_tid).holds<TypeRef>()
                        && context.assignable_and_inferable_from_type_to(
                            elem_tid, written_ty.as<TypeRef>().decayed);

    const bool var_binds_ref = context.var_binds_ref(written_tid, elem_tid);

    TypeId tid = written_tid;
    OptId<ExecId> maybe_rhs_eid{};
    bool ok = true;
    if (by_ref) {

        const bool written_ty_contains_var = TypeTransformer<TypeContainsVar>{context}(written_tid);
        maybe_rhs_eid = try_checked_borrow(context, elem_eid, context.ref_is_mut(written_ty), span);

        if (maybe_rhs_eid.has_value() && written_ty_contains_var) {
            const auto maybe_inferred_tid = infer_type_from_exec(maybe_rhs_eid.as_id());
            if (maybe_inferred_tid.empty()) {
                return false;
            }
            tid = maybe_inferred_tid.as_id();
        }
    } else if (var_binds_ref
               || context.assignable_and_inferable_from_type_to(elem_tid, written_tid)) {
        maybe_rhs_eid = elem_eid;
    } else {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = elem_tid, .to = written_tid}));
        const Exec& iterable_exec = context.exec(iterable_eid);
        if (const auto maybe_inferred_tid = infer_type_from_exec(iterable_eid)) {
            dl.link(context.emplace_diagnostic_with_message_value(
                iterable_exec.span, diag_code::iterable_value_is_of_type, diag_type::note,
                DiagnosticTypeAfterMessage{.tid = maybe_inferred_tid.as_id()}));
            if (const auto maybe_did = context.try_def_for_type(maybe_inferred_tid.as_id())) {
                const Def& d = context.def(maybe_did.as_id());
                dl.link(context.emplace_diagnostic_with_message_value(
                    d.span, diag_code::declared_here, diag_type::note,
                    DiagnosticTypeBeforeMessage{.tid = maybe_inferred_tid.as_id()}));
            }
        }
        ok = false;
    }

    if (maybe_rhs_eid.has_value() && !by_ref && src == for_each_src::indexable) {
        maybe_rhs_eid = consume(body_lctx, maybe_rhs_eid.as_id());
    }
    ok &= maybe_rhs_eid.has_value();

    if (TypeTransformer<TypeContainsVar>{context}(tid)) {
        // fill in the var from the element type, keeping the written top-level mut
        if (!written_ty.holds<TypeRef>()
            && context.type(written_tid).mut == context.type(elem_tid).mut) {
            tid = elem_tid;
        } else {
            tid = context.with_written_mut(elem_tid, written_tid);
        }
    }

    const DefId did
        = context.register_def(name, false, false, 0, span, nullptr,
                               DefVariable{.type_id = tid, .allow_needless_mut = var_binds_ref});
    context.insert_variable(body_lctx.scope, name, did);
    push_local(prelude, did);
    locals.push_back(did);

    // push_back regardless of `ok` to minimize cascades
    if (maybe_rhs_eid.has_value()) {
        prelude.push_back_exec(emplace_init(did,
                                            context.mark_as_mutated(context.emplace_exec(
                                                ExecVariable{.def_id = did, .type_id = tid}, span)),
                                            maybe_rhs_eid.as_id(), span));
    }
    return ok;
}

OptId<ExecId> RuntimeSolver::handle_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                           const ast_stmt_t* stmt) {
    assert(stmt->type == AST_STMT_FOR_IN);
    const ast_stmt_for_in_t for_in = stmt->stmt.for_in_stmt;
    if (!for_in.each || !for_in.each->valid || !for_in.iterator || !for_in.body_stmt
        || for_in.body_stmt->type != AST_STMT_BLOCK) {
        return {};
    }
    if (for_in.compt) {
        return handle_for_compt(fid, lctx, block, stmt);
    }

    const Span span{context, fid, stmt};
    const LexicalCtx for_lctx{.scope = context.make_small_scope(lctx.scope, span), .map = lctx.map};
    InProgressBlock for_block{};

    OptId<ExecId> maybe_loop_eid{};
    const auto maybe_iterable_eid = solve_place(fid, for_lctx, for_in.iterator);
    const auto maybe_iterable_tid = maybe_iterable_eid.has_value()
                                        ? infer_type_from_exec(maybe_iterable_eid.as_id())
                                        : OptId<TypeId>{};
    if (maybe_iterable_tid.empty()) {
        maybe_loop_eid = solve_non_iterable_for_in(fid, for_lctx, stmt);
    } else if (context.exec(maybe_iterable_eid.as_id()).holds<ExecRange>()) {
        maybe_loop_eid
            = solve_range_for_in(fid, for_lctx, for_block, stmt, maybe_iterable_eid.as_id());
    } else if (const Type& decayed_ty = context.type(context.try_decay(maybe_iterable_tid.as_id()));
               decayed_ty.holds_any_of<TypeArr, TypeSlice>()
               || (decayed_ty.holds<TypeBuiltin>()
                   && decayed_ty.as<TypeBuiltin>().type == builtin_type::str)) {
        maybe_loop_eid
            = solve_indexable_for_in(fid, for_lctx, for_block, stmt, maybe_iterable_eid.as_id());
    } else if (decayed_ty.holds<TypeStruct>()) {
        maybe_loop_eid
            = solve_struct_for_in(fid, for_lctx, for_block, stmt, maybe_iterable_eid.as_id());
    } else {
        diag_not_iterable(context.exec(maybe_iterable_eid.as_id()).span, maybe_iterable_tid.as_id(),
                          diag_code::for_in_iterates_over_iterators_arrays_slices_strs_and_ranges);
        maybe_loop_eid = solve_non_iterable_for_in(fid, for_lctx, stmt);
    }

    if (maybe_loop_eid.empty()) {
        return {};
    }
    for_block.push_back_exec(maybe_loop_eid.as_id());
    block.push_back_exec(emplace_block_exec(for_block, for_lctx, span));
    return maybe_loop_eid;
}

OptId<ExecId> RuntimeSolver::solve_non_iterable_for_in(FileId fid, LexicalCtx lctx,
                                                       const ast_stmt_t* stmt) {
    // the iterable has already been diagnosed as not iterable, so code gen will never run; still
    // solve the body (with the each var bound to its written type, implicit or not, and left
    // uninitialized) to surface its diagnostics. the loop itself is a cooked dummy.
    const ast_stmt_t* body_stmt = stmt->stmt.for_in_stmt.body_stmt;
    const ast_param_t* each = stmt->stmt.for_in_stmt.each;
    const auto maybe_written_tid = resolve_type(fid, lctx, each->type);
    if (maybe_written_tid.empty()) {
        return {};
    }
    const TypeId tid = maybe_written_tid.as_id();
    const Span span{context, fid, stmt};
    const Span each_span{context, fid, each->first, each->last};
    const ExecId false_eid = context.emplace_compt_exec(ExecConst{ConstantValue{false}}, span);
    return solve_loop_core(fid, lctx, span, false_eid, true, nullptr, body_stmt,
                           [&](ExecId, LexicalCtx body_lctx, InProgressBlock& prelude) -> bool {
                               const SymbolId name = context.symbol_id(each->name);
                               const DefId did
                                   = context.register_def(name, false, false, 0, each_span, nullptr,
                                                          DefVariable{.type_id = tid});
                               context.insert_variable(body_lctx.scope, name, did);
                               push_local(prelude, did);
                               locals.push_back(did);
                               return false;
                           });
}

OptId<ExecId> RuntimeSolver::solve_range_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                                const ast_stmt_t* stmt, ExecId range_eid) {
    const ast_stmt_for_in_t for_in = stmt->stmt.for_in_stmt;
    const Span span{context, fid, stmt};
    const Span range_span = context.exec(range_eid).span;
    const ExecRange range = context.exec(range_eid).as<ExecRange>();
    const bool inclusive = range.inclusive;

    const auto maybe_written_tid = resolve_type(fid, lctx, for_in.each->type);
    if (maybe_written_tid.empty()) {
        return {};
    }
    OptId<ExecId> maybe_start_eid = range.start;
    OptId<ExecId> maybe_end_eid = range.end;
    if (const Type& written_ty = context.type(maybe_written_tid.as_id());
        written_ty.holds<TypeBuiltin>() && context.exec(range.start).holds<ExecConst>()
        && context.exec(range.end).holds<ExecConst>()) {
        const TypeId into_tid = context.emplace_type(written_ty.value, written_ty.span, false);
        const auto maybe_start_conv = context.try_convert_to(range.start, into_tid);
        const auto maybe_end_conv = context.try_convert_to(range.end, into_tid);
        if (maybe_start_conv.has_value() && maybe_end_conv.has_value()) {
            maybe_start_eid = maybe_start_conv;
            maybe_end_eid = maybe_end_conv;
        }
    }
    const auto maybe_start_tid = infer_type_from_exec(maybe_start_eid.as_id());
    if (maybe_start_tid.empty()) {
        return {};
    }
    const Type& start_ty = context.type(maybe_start_tid.as_id());
    const TypeId elem_tid = context.emplace_type(start_ty.value, start_ty.span, false);

    std::optional<ConstantValue> maybe_one{};
    if (const Type& elem_ty = context.type(elem_tid); elem_ty.holds<TypeBuiltin>()) {
        maybe_one = inc_dec_one_for(elem_ty.as<TypeBuiltin>().type);
    }
    if (!maybe_one.has_value() || !ExecConst{maybe_one.value()}.is_integral()) {
        diag_not_iterable(range_span, elem_tid,
                          diag_code::for_in_iterates_over_iterators_arrays_slices_strs_and_ranges);
        return solve_non_iterable_for_in(fid, lctx, stmt);
    }

    const Span start_span = context.exec(maybe_start_eid.as_id()).span;
    const Span end_span = context.exec(maybe_end_eid.as_id()).span;
    const TypeId idx_tid = context.emplace_type(context.type(elem_tid).value, start_span, true);
    const DefId idx_did = emplace_hidden_local(block, context.symbol_id<"for index">(), idx_tid,
                                               start_span, maybe_start_eid);
    const DefId end_did = emplace_hidden_local(block, context.symbol_id<"for end">(), elem_tid,
                                               end_span, maybe_end_eid);
    const auto idx_var = [&] {
        return context.emplace_exec(ExecVariable{.def_id = idx_did, .type_id = idx_tid},
                                    start_span);
    };
    const auto idx_val = [&] {
        return context.emplace_exec(ExecVariable{.def_id = idx_did, .type_id = elem_tid},
                                    start_span);
    };
    const auto end_var = [&] {
        return context.emplace_exec(ExecVariable{.def_id = end_did, .type_id = elem_tid}, end_span);
    };
    const auto inc_idx = [&] {
        return context.emplace_exec(
            ExecCompoundAssignment{
                .lhs = idx_var(),
                .rhs = context.emplace_compt_exec(ExecConst{maybe_one.value()}, range_span),
                .op = binary_op::plus,
                .yield_old = false},
            range_span);
    };
    const auto idx_less_than_end = [&](binary_op op) {
        return context.emplace_exec(ExecBinary{.lhs = idx_var(), .rhs = end_var(), .op = op},
                                    range_span);
    };

    if (!inclusive) {
        return solve_loop_core(
            fid, lctx, span, idx_less_than_end(binary_op::less_than), false, nullptr,
            for_in.body_stmt, [&](ExecId, LexicalCtx body_lctx, InProgressBlock& prelude) -> bool {
                const bool ok = bind_for_each_var(fid, body_lctx, prelude, for_in.each, idx_val(),
                                                  for_each_src::range, range_eid);
                prelude.push_back_exec(inc_idx());
                return ok;
            });
    }

    const TypeId go_tid = context.emplace_type(
        context.type(context.type_for_builtin(builtin_type::boolean)).value, range_span, true);
    const DefId go_did
        = emplace_hidden_local(block, context.symbol_id<"for continue">(), go_tid, range_span,
                               idx_less_than_end(binary_op::less_than_or_equal));
    const auto go_var = [&] {
        return context.emplace_exec(ExecVariable{.def_id = go_did, .type_id = go_tid}, range_span);
    };

    return solve_loop_core(
        fid, lctx, span, go_var(), false, nullptr, for_in.body_stmt,
        [&](ExecId, LexicalCtx body_lctx, InProgressBlock& prelude) -> bool {
            const bool ok = bind_for_each_var(fid, body_lctx, prelude, for_in.each, idx_val(),
                                              for_each_src::range, range_eid);
            InProgressBlock then_block{};
            then_block.push_back_exec(inc_idx());
            InProgressBlock else_block{};
            else_block.push_back_exec(context.emplace_exec(
                ExecAssignment{
                    .lhs = context.mark_as_mutated(go_var()),
                    .rhs = context.emplace_compt_exec(ExecConst{ConstantValue{false}}, range_span)},
                range_span));
            prelude.push_back_exec(context.emplace_exec(
                ExecBranch{.condition = idx_less_than_end(binary_op::less_than),
                           .then_block = emplace_block_exec(then_block, body_lctx, range_span),
                           .else_block = emplace_block_exec(else_block, body_lctx, range_span)},
                range_span));
            return ok;
        });
}

OptId<ExecId> RuntimeSolver::solve_indexable_for_in(FileId fid, LexicalCtx lctx,
                                                    InProgressBlock& block, const ast_stmt_t* stmt,
                                                    ExecId seq_eid) {
    const ast_stmt_for_in_t for_in = stmt->stmt.for_in_stmt;
    const Span span{context, fid, stmt};
    const Span seq_span = context.exec(seq_eid).span;
    const TypeId seq_tid = infer_type_from_exec(seq_eid).as_id();
    const Type seq_ty = context.type(seq_tid);

    TypeId var_tid = seq_tid;
    bool deref = false;
    OptId<ExecId> maybe_init_eid{};
    if (seq_ty.holds<TypeRef>()) {
        deref = true;
        maybe_init_eid = seq_eid;
    } else if (seq_ty.holds_any_of<TypeSlice, TypeBuiltin>() || !context.is_lvalue(seq_eid)) {
        maybe_init_eid = consume(lctx, seq_eid);
    } else {
        deref = true;
        maybe_init_eid = try_checked_borrow(context, seq_eid, seq_ty.mut, seq_span);
        if (maybe_init_eid.has_value()) {
            const auto maybe_ref_tid = infer_type_from_exec(maybe_init_eid.as_id());
            if (maybe_ref_tid.empty()) {
                return {};
            }
            var_tid = maybe_ref_tid.as_id();
        }
    }
    if (maybe_init_eid.empty()) {
        return {};
    }

    const DefId seq_did = emplace_hidden_local(block, context.symbol_id(seq_span), var_tid,
                                               seq_span, maybe_init_eid);
    const bool deref_mut = deref && context.ref_is_mut(context.type(var_tid));
    const auto seq_base = [&] {
        ExecId eid
            = context.emplace_exec(ExecVariable{.def_id = seq_did, .type_id = var_tid}, seq_span);
        if (deref) {
            eid = context.emplace_exec(ExecDeref{.dereferenced = eid, .mut = deref_mut}, seq_span);
        }
        return eid;
    };

    const builtin_type usize_bt = context.builtin_usize_type();
    const auto usize_const = [&](uint64_t value) {
        return context.emplace_compt_exec(
            ExecConst{ConstantValue{value}}.try_cast_to(context, usize_bt).value(), seq_span);
    };

    const Type& container_ty = context.type(context.try_decay(var_tid));
    const ExecId len_eid
        = container_ty.holds<TypeArr>()
              ? usize_const(static_cast<uint64_t>(container_ty.as<TypeArr>().canonical_size))
              : context.emplace_exec(ExecBuiltinAccess{.from = seq_base(),
                                                       .kind = container_ty.holds<TypeSlice>()
                                                                   ? builtin_access::slice_len
                                                                   : builtin_access::str_len},
                                     seq_span);

    const TypeId idx_tid
        = context.emplace_type(context.type(context.usize_type()).value, seq_span, true);
    const DefId idx_did = emplace_hidden_local(block, context.symbol_id<"for index">(), idx_tid,
                                               seq_span, usize_const(0));
    const auto idx_var = [&] {
        return context.emplace_exec(ExecVariable{.def_id = idx_did, .type_id = idx_tid}, seq_span);
    };

    const ExecId cond_eid = context.emplace_exec(
        ExecBinary{.lhs = idx_var(), .rhs = len_eid, .op = binary_op::less_than}, seq_span);

    return solve_loop_core(fid, lctx, span, cond_eid, false, nullptr, for_in.body_stmt,
                           [&](ExecId, LexicalCtx body_lctx, InProgressBlock& prelude) -> bool {
                               const ExecId elem_eid = context.emplace_exec(
                                   ExecSubscript{.base = seq_base(), .index = idx_var()}, seq_span);
                               const bool ok
                                   = bind_for_each_var(fid, body_lctx, prelude, for_in.each,
                                                       elem_eid, for_each_src::indexable, seq_eid);
                               prelude.push_back_exec(context.emplace_exec(
                                   ExecCompoundAssignment{.lhs = idx_var(),
                                                          .rhs = usize_const(1),
                                                          .op = binary_op::plus,
                                                          .yield_old = false},
                                   seq_span));
                               return ok;
                           });
}

OptId<ExecId> RuntimeSolver::solve_struct_for_in(FileId fid, LexicalCtx lctx,
                                                 InProgressBlock& block, const ast_stmt_t* stmt,
                                                 ExecId iterable_eid) {
    const Exec& iterable = context.exec(iterable_eid);
    const Span iterable_span = iterable.span;
    const bool borrowed = iterable.holds<ExecBorrow>();
    const ExecId struct_eid = borrowed ? iterable.as<ExecBorrow>().borrowee : iterable_eid;
    const TypeId struct_tid = context.try_decay(infer_type_from_exec(struct_eid).as_id());
    const DefId struct_did
        = def_visitor.visit_as_independent(context.type(struct_tid).as<TypeStruct>().def_id);
    if (!context.def(struct_did).holds<DefStruct>()) {
        return {};
    }
    const ScopeId struct_scope = context.def(struct_did).as<DefStruct>().scope;
    const auto method_did = [&](SymbolId name) -> OptId<DefId> {
        const auto maybe_did = context.look_up_local_variable(struct_scope, name);
        if (maybe_did.empty()) {
            return {};
        }
        return context.try_func_did(def_visitor.visit_as_dependent(maybe_did.as_id()));
    };
    if (!borrowed && method_did(context.symbol_id<"next">()).has_value()) {
        return solve_iterator_for_in(fid, lctx, block, stmt, iterable_eid);
    }

    // `&s` and refs iterate by `iter`/`iter_mut`, values by `into_iter`
    const bool by_ref = borrowed || iterable.holds<ExecDeref>();
    const bool mut = borrowed ? iterable.as<ExecBorrow>().mut
                              : iterable.holds<ExecDeref>() && iterable.as<ExecDeref>().mut;
    const SymbolId method_sid = !by_ref ? context.symbol_id<"into_iter">()
                                : mut   ? context.symbol_id<"iter_mut">()
                                        : context.symbol_id<"iter">();
    const SymbolId contract_sid = !by_ref ? context.symbol_id<"IntoIter">()
                                  : mut   ? context.symbol_id<"IterMut">()
                                          : context.symbol_id<"Iter">();
    // any instance of the contract, since its element type isn't known here
    const auto contract_origin = context.look_up_scoped_type(
        context.root_scope(), context.freeze_id_vec({context.symbol_id<"std">(), contract_sid}),
        Span::generated());
    bool has_contract = false;
    if (contract_origin.has_value()) {
        context.contract_set_for_struct_did(struct_did).for_each([&](auto entry) {
            has_contract = entry.val().has_value()
                           && context.contract_origin(entry.key()) == contract_origin.as_id();
            return !has_contract;
        });
    }
    const auto maybe_fn_did = method_did(method_sid);
    const auto maybe_fn = maybe_fn_did.has_value()
                              ? context.def(maybe_fn_did.as_id()).try_as<DefFunction>()
                              : std::nullopt;
    if (!has_contract || !maybe_fn || maybe_fn->params.len() != 1 || maybe_fn->return_type.empty()
        || !context.type(maybe_fn->return_type.as_id()).holds<TypeStruct>()) {
        diag_not_iterable(iterable_span, infer_type_from_exec(iterable_eid),
                          diag_code::for_in_iterates_over_iterators_arrays_slices_strs_and_ranges);
        return solve_non_iterable_for_in(fid, lctx, stmt);
    }

    const auto maybe_self_eid = by_ref ? try_checked_borrow(context, struct_eid, mut, iterable_span)
                                       : consume(lctx, struct_eid);
    if (maybe_self_eid.empty()) {
        return {};
    }
    const ExecId iter_eid = context.emplace_exec(
        ExecFnCall{.callee = emplace_fn_ptr_exec(context, maybe_fn_did.as_id(), iterable_span),
                   .args = context.freeze_id_vec({maybe_self_eid.as_id()})},
        iterable_span);
    return solve_iterator_for_in(fid, lctx, block, stmt, iter_eid);
}

OptId<ExecId> RuntimeSolver::solve_iterator_for_in(FileId fid, LexicalCtx lctx,
                                                   InProgressBlock& block, const ast_stmt_t* stmt,
                                                   ExecId iterable_eid) {
    const ast_stmt_for_in_t for_in = stmt->stmt.for_in_stmt;
    const Span span{context, fid, stmt};
    const Span iterable_span = context.exec(iterable_eid).span;
    const TypeId iterable_tid = infer_type_from_exec(iterable_eid).as_id();
    const DefId struct_did
        = def_visitor.visit_as_independent(context.type(iterable_tid).as<TypeStruct>().def_id);
    if (!context.def(struct_did).holds<DefStruct>()) {
        return {};
    }

    const auto fail = [&] -> OptId<ExecId> {
        const bool is_range = context.def(struct_did).name == context.symbol_id<"Range">()
                              && context.is_intrinsic(struct_did);
        diag_not_iterable(
            iterable_span, iterable_tid,
            is_range ? diag_code::write_the_range_directly_in_the_for_statement
                     : diag_code::for_in_iterates_over_iterators_arrays_slices_strs_and_ranges);
        return solve_non_iterable_for_in(fid, lctx, stmt);
    };

    OptId<DefId> maybe_next_did = context.look_up_variable(
        context.def(struct_did).as<DefStruct>().scope, context.symbol_id<"next">());
    if (maybe_next_did.has_value()) {
        maybe_next_did
            = context.try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_next_did.as_id()));
    }
    if (maybe_next_did.empty()) {
        return fail();
    }
    const DefId next_did = def_visitor.visit_as_dependent(maybe_next_did.as_id());
    if (!context.def(next_did).holds<DefFunction>()) {
        return fail();
    }
    const DefFunction next_fn = context.def(next_did).as<DefFunction>();
    if (next_fn.return_type.empty() || next_fn.params.len() != 1) {
        return fail();
    }
    const Type self_ty = context.type(context.def(next_fn.params.get(0)).as<DefVariable>().type_id);
    if (!self_ty.holds<TypeRef>()) {
        return fail();
    }

    const TypeId opt_tid = next_fn.return_type.as_id();
    if (!context.type(opt_tid).holds<TypeVariant>()) {
        return fail();
    }
    const DefId opt_did
        = def_visitor.visit_as_independent(context.type(opt_tid).as<TypeVariant>().def_id);
    if (!context.def(opt_did).holds<DefVariant>()) {
        return fail();
    }
    const auto maybe_some_did = context.look_up_scoped_type(
        context.def(opt_did).as<DefVariant>().scope,
        context.freeze_id_vec({context.symbol_id<"Some">()}), iterable_span);
    if (maybe_some_did.empty() || !context.def(maybe_some_did.as_id()).holds<DefVariantField>()
        || context.def(maybe_some_did.as_id()).as<DefVariantField>().members.len() != 1) {
        return fail();
    }
    const DefId some_did = maybe_some_did.as_id();
    const DefId payload_did
        = context.def_id(context.def(some_did).as<DefVariantField>().members.get(0));
    const TypeId item_tid = context.def(payload_did).as<DefVariable>().type_id;

    const OptId<DefId> maybe_iterator_did = context.look_up_scoped_type_generic(
        def_visitor, context.root_scope(),
        context.freeze_id_vec({context.symbol_id<"std">(), context.symbol_id<"Iterator">()}),
        Span::generated(),
        context.emplace_generic_arg_id_slice(
            context.freeze_id_vec({context.emplace_generic_arg(item_tid)})));
    if (maybe_iterator_did.empty()
        || !context.struct_has_contract(
            def_visitor, struct_did, def_visitor.visit_as_dependent(maybe_iterator_did.as_id()))) {
        return fail();
    }

    const bool thru_ref = context.exec(iterable_eid).holds<ExecDeref>();
    const auto maybe_init_eid = thru_ref
                                    ? try_checked_borrow(context, iterable_eid,
                                                         context.ref_is_mut(self_ty), iterable_span)
                                    : consume(lctx, iterable_eid);
    if (maybe_init_eid.empty()) {
        return {};
    }
    const TypeId it_tid
        = thru_ref ? infer_type_from_exec(maybe_init_eid.as_id()).as_id()
                   : context.emplace_type(context.type(iterable_tid).value, iterable_span, true);
    const DefId it_did = emplace_hidden_local(block, context.symbol_id(iterable_span), it_tid,
                                              iterable_span, maybe_init_eid);
    const TypeId next_val_tid
        = context.emplace_type(context.type(opt_tid).value, iterable_span, true);

    const ExecId true_eid
        = context.emplace_compt_exec(ExecConst{ConstantValue{true}}, iterable_span);

    return solve_loop_core(
        fid, lctx, span, true_eid, false, nullptr, for_in.body_stmt,
        [&](ExecId loop_eid, LexicalCtx body_lctx, InProgressBlock& prelude) -> bool {
            const ExecId it_var = context.emplace_exec(
                ExecVariable{.def_id = it_did, .type_id = it_tid}, iterable_span);
            const auto maybe_self_eid
                = thru_ref ? it_var
                           : try_checked_borrow(context, it_var, context.ref_is_mut(self_ty),
                                                iterable_span);
            if (maybe_self_eid.empty()) {
                return false;
            }
            const ExecId call_eid = context.emplace_exec(
                ExecFnCall{.callee = emplace_fn_ptr_exec(context, next_did, iterable_span),
                           .args = context.freeze_id_vec({maybe_self_eid.as_id()})},
                iterable_span);
            const DefId next_val_did = emplace_hidden_local(
                prelude, context.symbol_id<"for next">(), next_val_tid, iterable_span, call_eid);
            const auto next_val_var = [&] {
                return context.emplace_exec(
                    ExecVariable{.def_id = next_val_did, .type_id = next_val_tid}, iterable_span);
            };

            const ExecId discrim_eid = context.emplace_exec(
                ExecBuiltinAccess{.from = next_val_var(),
                                  .kind = builtin_access::variant_discriminant},
                iterable_span);
            const ExecId some_idx_eid = context.emplace_exec(
                ExecConst{context.def(some_did).member_idx}
                    .try_down_convert_to(
                        context.def(opt_did).as<DefVariant>().type_of_discriminant())
                    .value(),
                iterable_span);
            InProgressBlock exit_block{};
            exit_block.push_back_exec(context.emplace_exec(
                ExecJump{.block = loop_eid, .spot = jump_spot::end}, iterable_span));
            current_loop_has_break = true;
            prelude.push_back_exec(context.emplace_exec(
                ExecBranch{.condition
                           = context.emplace_exec(ExecBinary{.lhs = discrim_eid,
                                                             .rhs = some_idx_eid,
                                                             .op = binary_op::bool_not_equal},
                                                  iterable_span),
                           .then_block = emplace_block_exec(exit_block, body_lctx, iterable_span),
                           .else_block = {}},
                iterable_span));

            const ExecId payload_eid = context.emplace_exec(
                ExecMemberAccess{.owner = next_val_var(), .member = payload_did}, iterable_span);
            if (!bind_for_each_var(fid, body_lctx, prelude, for_in.each, payload_eid,
                                   for_each_src::iterator, iterable_eid)) {
                return false;
            }
            const DefId each_did = locals.back();
            if (!context.type(context.def(each_did).as<DefVariable>().type_id).holds<TypeRef>()
                && !context.type_is_copyable(item_tid)) {
                const auto maybe_move_eid = consume(body_lctx, next_val_var());
                if (maybe_move_eid.empty()) {
                    return false;
                }
                prelude.push_back_exec(maybe_move_eid.as_id());
            }
            return true;
        });
}

OptId<ExecId> RuntimeSolver::handle_for_compt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                              const ast_stmt_t* stmt) {
    const ast_stmt_for_in_t for_in = stmt->stmt.for_in_stmt;
    const Span span{context, fid, stmt};
    const Span iterable_span{context, fid, for_in.iterator};

    const auto maybe_iterable_eid
        = ComptExprSolver{def_visitor}.solve_expr(fid, lctx.scope, for_in.iterator);
    if (maybe_iterable_eid.empty()) {
        return {};
    }
    const Exec iterable = context.exec(maybe_iterable_eid.as_id());

    llvm::SmallVector<ExecId> elems{};
    const auto exceeds_cap = [&] { return elems.size() > MAX_COMPT_FOR_ITERATIONS; };
    bool iterable_ok = false;
    if (iterable.is_list()) {
        iterable_ok = true;
        for (size_t i = 0; i < iterable.list_len() && !exceeds_cap(); ++i) {
            elems.push_back(iterable.list_elem(context, i));
        }
    } else if (iterable.holds<ExecConst>() && iterable.as<ExecConst>().holds<SymbolId>()) {
        iterable_ok = true;
        const std::string chars{context.symbol(iterable.as<ExecConst>().as<SymbolId>())};
        for (size_t i = 0; i < chars.size() && !exceeds_cap(); ++i) {
            const auto c = static_cast<uint8_t>(chars[i]);
            elems.push_back(context.emplace_compt_exec(ExecConst{ConstantValue{c}}, iterable_span));
        }
    } else if (iterable.holds<ExecRange>()) {
        const ExecRange range = iterable.as<ExecRange>();
        const auto maybe_start = context.exec(range.start).try_as<ExecConst>();
        const auto maybe_end = context.exec(range.end).try_as<ExecConst>();
        if (maybe_start.has_value() && maybe_end.has_value() && maybe_start->is_integral()
            && maybe_end->is_integral()) {
            iterable_ok = true;
            const ExecConst start = maybe_start.value();
            const ExecConst end = maybe_end.value();
            const builtin_type bt = start.type_builtin();
            const auto push_elem = [&](ConstantValue value) {
                const auto maybe_elem = ExecConst{value}.try_cast_to(context, bt);
                if (maybe_elem.has_value()) {
                    elems.push_back(context.emplace_compt_exec(maybe_elem.value(), iterable_span));
                }
            };
            if (start.is_signed_integral()) {
                const int64_t last = end.to_i64();
                for (int64_t v = start.to_i64(); range.inclusive ? v <= last : v < last; ++v) {
                    push_elem(ConstantValue{v});
                    if (v == last || exceeds_cap()) {
                        break;
                    }
                }
            } else {
                const uint64_t last = end.to_size();
                for (uint64_t v = start.to_size(); range.inclusive ? v <= last : v < last; ++v) {
                    push_elem(ConstantValue{v});
                    if (v == last || exceeds_cap()) {
                        break;
                    }
                }
            }
        }
    }
    const bool exceeded = exceeds_cap();
    if (exceeded) {
        elems.resize(MAX_COMPT_FOR_ITERATIONS);
    }
    if (!iterable_ok) {
        diag_not_iterable(iterable_span, infer_type_from_exec(maybe_iterable_eid.as_id()),
                          diag_code::for_compt_iterates_over_compt_lists_strs_and_ranges);
        return {};
    }

    const auto maybe_written_tid = resolve_type(fid, lctx, for_in.each->type);
    if (maybe_written_tid.empty()) {
        return {};
    }
    const TypeId written_tid = maybe_written_tid.as_id();
    const bool infer = TypeTransformer<TypeContainsVar>{context}(written_tid);
    const SymbolId name = context.symbol_id(for_in.each->name);
    const Span var_span{context, fid, for_in.each->first, for_in.each->last};
    const Span body_span{context, fid, for_in.body_stmt};

    const bool outer_inside_compt_for = inside_compt_for;
    inside_compt_for = true;

    InProgressBlock expansion{};
    bool cooked = false;
    for (const ExecId elem_eid : elems) {
        OptId<ExecId> maybe_value_eid = elem_eid;
        if (!infer && context.exec(elem_eid).holds<ExecConst>()) {
            if (const auto maybe_conv = context.try_convert_to(elem_eid, written_tid)) {
                maybe_value_eid = maybe_conv;
            }
        }
        const auto maybe_elem_tid = infer_type_from_exec(maybe_value_eid.as_id());
        if (maybe_elem_tid.empty()) {
            cooked = true;
            break;
        }
        TypeId tid = written_tid;
        if (infer) {
            tid = maybe_elem_tid.as_id();
        } else if (!context.assignable_and_inferable_from_type_to(maybe_elem_tid.as_id(),
                                                                  written_tid)) {
            context.emplace_diagnostic_with_message_value(
                var_span, diag_code::cannot_convert_value_of_type, diag_type::error,
                DiagnosticTypeToType{.from = maybe_elem_tid.as_id(), .to = written_tid});
            cooked = true;
            break;
        }

        const LexicalCtx iter_lctx{.scope = context.make_small_scope(lctx.scope, body_span),
                                   .map = lctx.map};
        const DefId did
            = context.register_def(name, true, true, 0, var_span, nullptr,
                                   DefVariable{.type_id = tid, .compt_value = maybe_value_eid});
        context.insert_variable(iter_lctx.scope, name, did);
        InProgressBlock iteration{};
        push_local(iteration, did);
        const SpanSolve outer_solve = context.enter_solve();
        const auto maybe_body_eid = solve_block(fid, iter_lctx, for_in.body_stmt);
        context.exit_solve(outer_solve);
        if (maybe_body_eid.empty()) {
            cooked = true;
            continue;
        }
        iteration.push_back_exec(maybe_body_eid.as_id());
        expansion.push_back_exec(emplace_block_exec(iteration, iter_lctx, body_span));
    }

    inside_compt_for = outer_inside_compt_for;

    if (exceeded && !cooked) {
        context.emplace_diagnostic_with_message_value(
            iterable_span, diag_code::maximum_compt_for_iterations_exceeded, diag_type::error,
            DiagnosticSymbolAfterMessage{
                .sid = context.symbol_id(std::to_string(MAX_COMPT_FOR_ITERATIONS))});
        return {};
    }

    if (cooked) {
        return {};
    }
    const ExecId eid = emplace_block_exec(expansion, lctx, span);
    block.push_back_exec(eid);
    return eid;
}

} // namespace hir
