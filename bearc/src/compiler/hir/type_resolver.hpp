//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_TYPE_RESOLVER_HPP
#define COMPILER_HIR_TYPE_RESOLVER_HPP

#include "compiler/ast/type.h"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/run_time_solver.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/token.h"
#include <optional>

namespace hir {

class TypeResolver {
    DefVisitor& def_visitor;
    Context& context;

    [[nodiscard]] OptId<TypeId> type_base(FileId fid, ScopeId scope, const ast_type_t* type,
                                          bool need_layout_info) {
        auto maybe_builtin = id_tkn_slice_to_maybe_builtin(type->type.base.id);

        const bool mut = type->type.base.mut;

        if (maybe_builtin.has_value()) {
            return context.emplace_type(TypeBuiltin{maybe_builtin.value()},
                                        Span(context, fid, type->first, type->last), mut);
        }

        if (type->type.base.id.len == 1 && type->type.base.id.start[0]->type == TOK_VAR) {
            return context.emplace_type(TypeVar{}, Span(context, fid, type->first, type->last),
                                        mut);
        }

        auto scoped_id_contains_var = +[](token_ptr_slice_t id_slice) -> bool {
            for (size_t i = 0; i < id_slice.len; i++) {
                if (id_slice.start[i]->type == TOK_VAR) {
                    return true;
                }
            }
            return false;
        };

        if (type->type.base.id.len > 1 && scoped_id_contains_var(type->type.base.id)) {
            context.emplace_diagnostic(Span(context, fid, type->first, type->last),
                                       diag_code::var_cannot_be_part_of_a_scoped_identifier,
                                       diag_type::error);
            return std::nullopt;
        }

        Span id_span{fid, context.ast(fid).buffer(), type->type.base.id.start[0],
                     type->type.base.id.start[type->type.base.id.len - 1]};

        const auto sid_slice = context.symbol_slice(type->type.base.id);

        const auto prior_error_cnt = context.error_count();
        OptId<DefId> maybe_type
            = context.look_up_scoped_type(scope, sid_slice, id_span, &def_visitor);
        if (maybe_type.empty() && context.error_count() > prior_error_cnt) {
            return {}; // already reported
        }

        Span span{context, fid, type->first, type->last};

        if (maybe_type.has_value()) {
            const ast_stmt_t* type_node = context.def_ast_node(maybe_type.as_id());
            const bool is_deftype = type_node && type_node->type == AST_STMT_DEFTYPE;
            auto did = (need_layout_info || is_deftype)
                           ? def_visitor.visit_as_dependent(maybe_type.as_id())
                           : def_visitor.visit_as_transparent(maybe_type.as_id());

            const Def& def = context.def(did);

            if (def.holds<DefDeftype>()) {
                return deftype_type(did, span, mut);
            }

            if (is_deftype) {
                return {};
            }

            if (context.def_or_recursive_parent_of_def_is_unspecialized_generic(did)) {
                // bare means all defaults
                if (const auto maybe_inst
                    = context.try_all_defaults_instance(def_visitor, did, span)) {
                    if (maybe_inst->empty()) {
                        return {};
                    }
                    return generic_instance_type(maybe_inst->as_id(), {}, span, mut,
                                                 need_layout_info);
                }
                const Def& def = context.def(did);
                const auto d0 = context.emplace_diagnostic_with_message_value(
                    span, diag_code::raw_use_of_generic_type, diag_type::error,
                    DiagnosticSymbolAfterMessage{.sid = def.name});
                const auto d1 = context.emplace_diagnostic_with_message_value(
                    def.span, diag_code::declared_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = def.name});
                context.link_diagnostic(d0, d1);
                return {};
            }

            if (context.is_struct(did)) {
                return context.emplace_type(
                    TypeStruct{
                        .def_id = did,
                        .gen_args_slice = {},
                    },
                    span, mut); // not generic
            }
            if (context.is_variant(did)) {
                return context.emplace_type(
                    TypeVariant{.def_id = did, .gen_args_slice = {}, .generic = false}, span,
                    mut); // not generic
            }
            if (context.is_union(did)) {
                return context.emplace_type(TypeUnion{.def_id = did}, span, mut);
            }

            // special case diagnostic for bare variant fields
            if (context.is_variant_field(did)) {
                DiagLinker dl{context};
                dl.link(context.emplace_diagnostic_with_message_value(
                    span, diag_code::raw_use_of_variant_field, diag_type::error,
                    DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice}));
                dl.link(context.emplace_diagnostic(
                    span, diag_code::variant_fields_cannot_be_used_as_types_outside_of_a_variant,
                    diag_type::note, DiagnosticInfoNoPreview{}));
                if (const auto maybe_parent = context.def(did).parent) {
                    if (sid_slice.len() > 1) {
                        dl.link(context.emplace_diagnostic_with_message_value(
                            span, diag_code::replace_with, diag_type::help,
                            DiagnosticIdentifierAfterMessage{
                                .sid_slice = context.canonical_name(maybe_parent.as_id())}));
                    } else {
                        dl.link(context.emplace_diagnostic_with_message_value(
                            span, diag_code::replace_with, diag_type::help,
                            DiagnosticSymbolAfterMessage{
                                .sid = context.def(maybe_parent.as_id()).name}));
                    }
                }
                return {};
            }
        }

        auto maybe = context.look_up_scoped_variable(scope, sid_slice, id_span, &def_visitor);
        if (maybe.empty()) {
            maybe = context.look_up_scoped_namespace(scope, sid_slice, id_span);
        }

        if (maybe) {
            report_not_a_type(maybe.as_id(), id_span);
            return {};
        }

        context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, id_span);
        return {};
    }

    TypeId deftype_type(DefId did, Span span, bool mut) {
        const TypeId orig_tid = context.def(did).as<DefDeftype>().type;
        const Type& orig_type = context.type(orig_tid);
        const ast_stmt_t* node = context.def_ast_node(did);
        // skip generated deftypes (e.g. generic params)
        if (mut && node && node->type == AST_STMT_DEFTYPE && orig_type.holds<TypeRef>()) {
            report_mut_on_ref(orig_tid, span);
        }
        // make the true type
        const TypeId new_tid = context.emplace_type(orig_type.value, span, mut); // rebind mut here
        return context.emplace_type(TypeDeftype{.true_type = new_tid, .definition = did}, span,
                                    mut);
    }

    void report_not_a_type(DefId did, Span span) {
        const Def& def = context.def(did);
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::is_not_a_type, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
        dl.link(context.emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
    }

    void report_mut_on_ref(TypeId ref_tid, Span span) {
        DiagLinker dl{context};
        dl.link(context.emplace_diagnostic(span, diag_code::mut_has_no_effect_on_a_reference_type,
                                           diag_type::warning));
        dl.link(context.emplace_diagnostic_with_message_value(
            span, diag_code::replace_with, diag_type::help,
            DiagnosticTypeAfterMessage{
                .tid
                = context.emplace_ref(context.type(ref_tid).as<TypeRef>().decayed, true, span)}));
    }

    OptId<TypeId> type_ptr_ref(FileId fid, ScopeId scope, const ast_type_t* type) {
        const OptId<TypeId> maybe_inner
            = resolve_type(fid, scope, type->type.ptr_ref.inner, false); // don't need layout info

        if (!maybe_inner.has_value()) {
            return OptId<TypeId>{};
        }

        const TypeId inner_tid = maybe_inner.as_id();

        // when this is a pointer, *ty:
        if (type->type.ptr_ref.modifier->type == TOK_STAR) {
            return context.emplace_type(TypePtr{.inner = inner_tid},
                                        Span(context, fid, type->first, type->last),
                                        type->type.ptr_ref.mut);
        }
        // when this is a ref, &ty:
        const bool outer_mut_as_written = type->type.ptr_ref.mut;
        const bool inner_mut_as_written = context.type(inner_tid).mut;
        const Span ref_span{context, fid, type->first, type->last};
        const TypeId outer_tid = context.emplace_ref(inner_tid, outer_mut_as_written, ref_span);

        // this is actually malformed, but correctable (and was already corrected above)
        if (!outer_mut_as_written && inner_mut_as_written) {
            const auto outer = context.type(outer_tid);
            const auto d0 = context.emplace_diagnostic(
                outer.span, diag_code::immutable_reference_to_mut_value_is_malformed,
                diag_type::error);

            // give options for replacing help:

            // replace with &mut ty
            const TypeId other_option_tid = context.emplace_ref(inner_tid, true, ref_span);
            const auto d1 = context.emplace_diagnostic_with_message_value(
                outer.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = other_option_tid});

            // replace with &ty
            const auto d2 = context.emplace_diagnostic_with_message_value(
                outer.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = outer_tid});

            context.link_diagnostic(d0, d1);
            context.link_diagnostic(d1, d2);
        }
        // this is just silly but not as bad, so warn
        if (outer_mut_as_written && inner_mut_as_written) {
            const auto outer = context.type(outer_tid);
            const auto d0 = context.emplace_diagnostic(
                outer.span, diag_code::redundant_mut_reference_to_mut_value, diag_type::warning);
            // replace with &mut ty
            const auto d1 = context.emplace_diagnostic_with_message_value(
                outer.span, diag_code::replace_with, diag_type::help,
                DiagnosticTypeAfterMessage{.tid = outer_tid});
            context.link_diagnostic(d0, d1);
        }
        return outer_tid;
    }

    OptId<TypeId> type_arr(FileId fid, ScopeId scope, const ast_type_t* type,
                           bool need_layout_info) {
        auto maybe_inner = resolve_type(fid, scope, type->type.arr.inner, need_layout_info);

        if (!maybe_inner.has_value()) {
            return std::nullopt;
        }

        const auto maybe_size_exec = ComptExprSolver{context, def_visitor}.solve_array_len(
            fid, scope, type->type.arr.size_expr);

        if (maybe_size_exec.empty()) {
            return {};
        }

        const auto size = context.exec(maybe_size_exec.as_id())
                              .template as<ExecConst>()
                              .template as<uint64_t>();

        return context.emplace_type(TypeArr{.inner = maybe_inner.as_id(),
                                            .compt_size_expr = maybe_size_exec.as_id(),
                                            .canonical_size = size},
                                    Span(context, fid, type->first, type->last),
                                    type->type.arr.mut);
    }

    OptId<TypeId> type_slice(FileId fid, ScopeId scope, const ast_type_t* type) {
        auto maybe_inner
            = resolve_type(fid, scope, type->type.slice.inner, false); // don't need layout info

        if (!maybe_inner.has_value()) {
            return OptId<TypeId>{};
        }

        return context.emplace_type(TypeSlice{.inner = maybe_inner.as_id()},
                                    Span(context, fid, type->first, type->last),
                                    type->type.slice.mut);
    }

    OptId<TypeId> type_fn_ptr(FileId fid, ScopeId scope, const ast_type_t* type) {
        const auto* rt = type->type.fn_ptr.return_type;
        const bool should_have_rt = rt != nullptr;
        auto maybe_return_type = rt ? resolve_type(fid, scope, rt, false) : OptId<TypeId>{};

        // when should have return type, but doesn't, we're poisoned
        if (should_have_rt && !maybe_return_type.has_value()) {
            return OptId<TypeId>{};
        }
        if (maybe_return_type.has_value()) {
            const Type& rt_ty = context.type(maybe_return_type.as_id());
            if (rt_ty.holds<TypeBuiltin>() && rt_ty.as<TypeBuiltin>().type == builtin_type::voidd) {
                maybe_return_type = {};
            }
        }

        llvm::SmallVector<TypeId> tid_vec;
        auto ast_param_type_slice = type->type.fn_ptr.param_types;

        for (size_t i = 0; i < ast_param_type_slice.len; i++) {
            auto maybe_tid = resolve_type(fid, scope, ast_param_type_slice.start[i]);

            if (!maybe_tid.has_value()) {
                return OptId<TypeId>{};
            }

            if (type->type.fn_ptr.pack && i + 1 == ast_param_type_slice.len) {
                const Type& pack_ty = context.type(context.try_decay(maybe_tid.as_id()));
                if (!pack_ty.holds<TypeStruct>() || !pack_ty.as<TypeStruct>().anonymous) {
                    const ast_type_t* pack_ast = ast_param_type_slice.start[i];
                    context.emplace_diagnostic(Span(context, fid, pack_ast->first, pack_ast->last),
                                               diag_code::pack_param_must_have_a_tuple_type,
                                               diag_type::error);
                    return OptId<TypeId>{};
                }
                for (const auto didx :
                     context.def(pack_ty.as<TypeStruct>().def_id).as<DefStruct>().ordered_members) {
                    tid_vec.push_back(context.def(didx).as<DefVariable>().type_id);
                }
                continue;
            }

            tid_vec.push_back(maybe_tid.as_id());
        }

        IdSlice<TypeId> param_tid_slice = context.freeze_id_vec(tid_vec);

        return context.emplace_type(
            TypeFnPtr{.param_types = param_tid_slice, .return_type = maybe_return_type},
            Span(context, fid, type->first, type->last), type->type.fn_ptr.mut);
    }

    OptId<TypeId> type_typeof(FileId fid, ScopeId scope, const ast_type_t* type) {

        assert(type->tag == AST_TYPE_TYPEOF);

        const ast_expr_t* expr = type->type.type_of.of_expr;

        const Span typeof_span{context, fid, type->first, type->last};
        if (expr->type == AST_EXPR_ID) {
            auto sid = context.symbol_slice(expr->expr.id.slice);
            Span span{context, fid, expr->first, expr->last};
            auto maybe_did = context.look_up_scoped_variable(scope, sid, span, &def_visitor);
            if (maybe_did.empty()) {
                context.report_use_of_undeclared(scope, scope_kind::variable, sid, span);
                return {};
            }
            const Def& def = context.def(def_visitor.visit_as_dependent(maybe_did.as_id()));
            if (def.holds<DefVariable>()) {
                // keeps the binding's `mut`, but takes this span
                const Type& var_ty = context.type(def.as<DefVariable>().type_id);
                return context.emplace_type(var_ty.value, typeof_span, var_ty.mut);
            }
        }

        // unevaluated, so solve as a place to not move out of it
        const auto maybe_eid = RuntimeSolver{context, def_visitor}.solve_place(
            fid, LexicalCtx{.scope = scope, .map = context.make_persistent_move_map({})}, expr);

        if (maybe_eid.empty()) {
            return {};
        }

        const auto maybe_tid = context.infer_type_from_exec(maybe_eid.as_id());

        if (maybe_tid.empty()) {
            return {};
        }

        // make new type as to update span
        return context.emplace_type(context.type(maybe_tid.as_id()).value, typeof_span,
                                    type->type.type_of.mut);
    }

    OptId<TypeId> type_decay(FileId fid, ScopeId scope, const ast_type_t* type_node) {

        assert(type_node->tag == AST_TYPE_DECAY);

        auto maybe_tid = resolve_type(fid, scope, type_node->type.decay.inner);

        if (maybe_tid.empty()) {
            return std::nullopt; // poisoned
        }

        return decay_type(maybe_tid.as_id(), Span{context, fid, type_node->first, type_node->last});
    }

    OptId<TypeId> type_fn_ptr_part(FileId fid, ScopeId scope, const ast_type_t* type_node) {
        assert(type_node->tag == AST_TYPE_FN_PTR_PART);
        const auto maybe_tid = resolve_type(fid, scope, type_node->type.fn_ptr_part.fn_ptr);
        if (maybe_tid.empty()) {
            return std::nullopt; // poisoned
        }
        const Type& ty = context.type(maybe_tid.as_id());
        if (!ty.holds<TypeFnPtr>()) {
            const ast_type_t* inner = type_node->type.fn_ptr_part.fn_ptr;
            context.emplace_diagnostic_with_message_value(
                Span{context, fid, inner->first, inner->last}, diag_code::expected_a_fn_ptr_type,
                diag_type::error, DiagnosticTypeAfterMessage{.tid = maybe_tid.as_id()});
            return std::nullopt;
        }
        const TypeFnPtr fn_ptr = ty.as<TypeFnPtr>();
        const Span span{context, fid, type_node->first, type_node->last};
        if (type_node->type.fn_ptr_part.part == AST_FN_PTR_PART_RETURN) {
            const TypeId ret_tid = fn_ptr.return_type.has_value()
                                       ? fn_ptr.return_type.as_id()
                                       : context.type_for_builtin(builtin_type::voidd);
            // make new type as to update span
            return context.emplace_type(context.type(ret_tid).value, span,
                                        context.type(ret_tid).mut);
        }
        llvm::SmallVector<TypeId> param_tids{};
        for (HirSize i = 0; i < fn_ptr.param_types.len(); ++i) {
            param_tids.push_back(context.type_id(fn_ptr.param_types.get(i)));
        }
        return make_anon_struct_type(param_tids, false, span);
    }

    OptId<TypeId> type_struct_at(FileId fid, ScopeId scope, const ast_type_t* type_node) {
        assert(type_node->tag == AST_TYPE_STRUCT_AT);
        const ast_type_struct_at_t& struct_at = type_node->type.struct_at;
        const auto maybe_tid = resolve_type(fid, scope, struct_at.struct_type);
        if (maybe_tid.empty()) {
            return {};
        }
        const Type& ty = context.type(maybe_tid.as_id());
        if (!ty.holds<TypeStruct>()) {
            context.emplace_diagnostic_with_message_value(
                Span{context, fid, struct_at.struct_type->first, struct_at.struct_type->last},
                diag_code::not_a_struct, diag_type::error,
                DiagnosticTypeBeforeMessage{.tid = maybe_tid.as_id()});
            return {};
        }
        const DefId struct_did = def_visitor.visit_as_dependent(ty.as<TypeStruct>().def_id);
        if (!context.def(struct_did).holds<DefStruct>()) {
            return {}; // poisoned
        }
        const auto maybe_raw_idx
            = ComptExprSolver{context, def_visitor}.solve_usize(fid, scope, struct_at.index);
        if (!maybe_raw_idx.has_value()) {
            return {};
        }
        const auto maybe_idx = context.guard_member_index(struct_did, maybe_raw_idx.value(),
                                                          Span{context, fid, struct_at.index});
        if (!maybe_idx.has_value()) {
            return {};
        }
        const Def& member = context.def(context.def_id(
            context.def(struct_did).as<DefStruct>().ordered_members.get(maybe_idx.value())));
        if (!member.holds<DefVariable>()) {
            return {}; // poisoned
        }
        // make new type as to update span; `mut` on a member has no effect
        return context.emplace_type(context.type(member.as<DefVariable>().type_id).value,
                                    Span{context, fid, type_node->first, type_node->last}, false);
    }

    // aka tuple
    [[nodiscard]] OptId<TypeId> type_anon_struct(FileId fid, ScopeId scope, const ast_type_t* type,
                                                 bool need_layout_info) {
        assert(type->tag == AST_TYPE_ANON_STRUCT);
        llvm::SmallVector<TypeId> tid_vec{};
        const auto ty_slice = type->type.anon_struct.types;
        for (size_t i = 0; i < ty_slice.len; ++i) {
            const auto maybe_tid = resolve_type(fid, scope, ty_slice.start[i], need_layout_info);
            if (maybe_tid.empty()) {
                return {};
            }
            TypeId tid = maybe_tid.as_id();
            if (const Type& member_ty = context.type(tid); member_ty.mut) {
                const Span member_span = member_ty.span;
                tid = context.emplace_type(member_ty.value, member_span, false);
                DiagLinker dl{context};
                dl.link(context.emplace_diagnostic(member_span,
                                                   diag_code::mut_has_no_effect_on_a_tuple_member,
                                                   diag_type::warning));
                dl.link(context.emplace_diagnostic(
                    member_span, diag_code::replace_with, diag_type::help,
                    DiagnosticTypeAfterMessage{.tid = tid},
                    DiagnosticSubCode{.sub_code = diag_code::remove_unneeded_mut_qualifier}));
            }
            tid_vec.push_back(tid);
        }
        Span span{context, fid, type->first, type->last};

        return make_anon_struct_type(tid_vec, type->type.anon_struct.mut, span);
    }

    OptId<TypeId> type_generic(FileId fid, ScopeId scope, const ast_type_t* type_node,
                               bool need_layout_info) {

        assert(type_node->tag == AST_TYPE_GENERIC);

        const token_ptr_slice_t id_slice = type_node->type.generic.id;
        const Span span{context, fid, id_slice};

        const auto maybe_gen_args = ComptExprSolver{context, def_visitor}.lower_generic_args(
            fid, scope, type_node->type.generic.generic_args, need_layout_info);
        if (maybe_gen_args.empty()) {
            return {};
        }

        const HirSize prior_diag_cnt = context.diagnostic_count();

        const auto sid_slice = context.symbol_slice(id_slice);

        const OptId<DefId> maybe_instant = context.look_up_scoped_type_generic(
            def_visitor, scope, sid_slice, span, maybe_gen_args.as_id());

        const HirSize post_diag_cnt = context.diagnostic_count();

        if (maybe_instant.empty()) {
            // if no other issue and we just legit didn't find, then make sure to report
            if (prior_diag_cnt == post_diag_cnt) {
                context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, span);
            }
            return {}; // some issue or not found
        }

        return generic_instance_type(maybe_instant.as_id(), maybe_gen_args.as_id(),
                                     Span{context, fid, type_node->first, type_node->last},
                                     type_node->type.generic.mut, need_layout_info);
    }

    OptId<TypeId> generic_instance_type(DefId instance_did,
                                        OptId<GenericArgIdSliceId> maybe_gen_args, Span span,
                                        bool mut, bool need_layout_info) {
        const ast_stmt_t* node = context.def_ast_node(instance_did);
        const bool is_deftype = node && node->type == AST_STMT_DEFTYPE;
        need_layout_info || is_deftype ? def_visitor.visit_as_dependent(instance_did)
                                       : def_visitor.visit_as_transparent(instance_did);

        // e.g. `Foo..ValueType::i32`
        if (context.def(instance_did).holds<DefDeftype>()) {
            return deftype_type(instance_did, span, mut);
        }
        if (is_deftype) {
            return {}; // already reported
        }

        // the instance's own args include defaults
        if (const auto maybe_own = context.generic_args_for_def(instance_did)) {
            maybe_gen_args = maybe_own;
        }

        if (context.is_struct(instance_did)) {
            return context.emplace_type(
                TypeStruct{
                    .def_id = instance_did,
                    .gen_args_slice = maybe_gen_args,
                },
                span, mut);
        }
        if (context.is_variant(instance_did)) {
            return context.emplace_type(TypeVariant{.def_id = instance_did,
                                                    .gen_args_slice = maybe_gen_args,
                                                    .generic = true},
                                        span, mut);
        }
        if (node && node->type == AST_STMT_UNION_DEF) {
            return context.emplace_type(TypeUnion{.def_id = instance_did}, span, mut);
        }
        report_not_a_type(instance_did, span);
        return {};
    }

    // anonymous struct of the generic applied to each run of the struct's members
    OptId<TypeId> type_struct_apply_generic(FileId fid, ScopeId scope, const ast_type_t* type_node,
                                            bool need_layout_info) {
        assert(type_node->tag == AST_TYPE_STRUCT_APPLY_GENERIC);

        const ast_type_struct_apply_generic_t& sag = type_node->type.struct_apply_generic;
        const Span span{context, fid, type_node->first, type_node->last};
        const Span id_span{context, fid, sag.generic_id};
        const auto sid_slice = context.symbol_slice(sag.generic_id);

        const OptId<DefId> maybe_generic = context.look_up_scoped_type(scope, sid_slice, id_span);
        if (maybe_generic.empty()) {
            context.report_use_of_undeclared(scope, scope_kind::type, sid_slice, id_span);
            return {};
        }
        const DefId generic_did = def_visitor.visit_as_dependent(maybe_generic.as_id());
        const Def& generic_def = context.def(generic_did);
        if (!generic_def.holds<DefGenericStruct>() && !generic_def.holds<DefGenericVariant>()) {
            DiagLinker dl{context};
            dl.link(context.emplace_diagnostic_with_message_value(
                id_span, diag_code::is_not_generic, diag_type::error,
                DiagnosticSymbolBeforeMessage{.sid = generic_def.name}));
            dl.link(context.emplace_diagnostic_with_message_value(
                generic_def.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = generic_def.name}));
            return {};
        }

        const IdSlice<GenericParamId> params
            = generic_def.holds<DefGenericStruct>()
                  ? generic_def.as<DefGenericStruct>().generic_params
                  : generic_def.as<DefGenericVariant>().generic_params;
        for (const auto pidx : params) {
            const GenericParam param = context.gen_param(pidx);
            if (param.holds<GenericParamVariable>()) {
                DiagLinker dl{context};
                dl.link(context.emplace_diagnostic_with_message_value(
                    id_span,
                    diag_code::has_value_generic_params_which_struct_apply_generic_cannot_apply,
                    diag_type::error, DiagnosticSymbolBeforeMessage{.sid = generic_def.name}));
                dl.link(context.emplace_diagnostic_with_message_value(
                    param.span, diag_code::declared_here, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = param.name}));
                return {};
            }
        }

        const auto maybe_struct_tid = resolve_type(fid, scope, sag.struct_type, true);
        if (maybe_struct_tid.empty()) {
            return {};
        }
        const TypeId struct_tid = maybe_struct_tid.as_id();
        const Type& struct_ty = context.type(struct_tid);
        if (!struct_ty.holds<TypeStruct>()) {
            context.emplace_diagnostic_with_message_value(
                struct_ty.span, diag_code::not_a_struct, diag_type::error,
                DiagnosticTypeBeforeMessage{.tid = struct_tid});
            return {};
        }
        const Def& struct_def
            = context.def(def_visitor.visit_as_dependent(struct_ty.as<TypeStruct>().def_id));
        if (!struct_def.holds<DefStruct>()) {
            return {}; // poisoned
        }
        const IdSlice<DefId> members = struct_def.as<DefStruct>().ordered_members;

        if (members.len() % params.len()) {
            context.emplace_diagnostic_with_message_value(
                struct_ty.span,
                diag_code::has_a_member_count_not_a_multiple_of_the_generic_param_count_of,
                diag_type::error,
                DiagnosticTypeBeforeMessageAndSymbolAfter{.sid = generic_def.name,
                                                          .tid = struct_tid});
            return {};
        }

        llvm::SmallVector<GenericArgId> arg_vec{};
        for (const auto didx : members) {
            arg_vec.push_back(
                context.emplace_generic_arg(context.def(didx).as<DefVariable>().type_id));
        }
        TickableGenArgSlice targs{context.freeze_id_vec(arg_vec)};

        llvm::SmallVector<TypeId> tid_vec{};
        while (const auto maybe_chunk = targs.tick(params.len())) {
            const GenericArgIdSliceId gen_args
                = context.emplace_generic_arg_id_slice(maybe_chunk.value());
            const OptId<DefId> maybe_instant
                = context.try_generic_instantiation(def_visitor, generic_did, gen_args, span);
            if (maybe_instant.empty()) {
                return {};
            }
            const auto maybe_tid = generic_instance_type(maybe_instant.as_id(), gen_args, span,
                                                         false, need_layout_info);
            if (maybe_tid.empty()) {
                return {};
            }
            tid_vec.push_back(maybe_tid.as_id());
        }

        return make_anon_struct_type(tid_vec, sag.mut, span);
    }

  public:
    TypeResolver(Context& ctx, DefVisitor& def_visitor) : def_visitor{def_visitor}, context{ctx} {}

    [[nodiscard]] OptId<TypeId> resolve_type(FileId fid, ScopeId scope, const ast_type_t* type,
                                             bool need_layout_info) {
        switch (type->tag) {
        case AST_TYPE_BASE:
            return type_base(fid, scope, type, need_layout_info);

        case AST_TYPE_REF_PTR:
            return type_ptr_ref(fid, scope, type);

        case AST_TYPE_ARR:
            return type_arr(fid, scope, type, need_layout_info);

        case AST_TYPE_SLICE:
            return type_slice(fid, scope, type);

        case AST_TYPE_GENERIC:
            return type_generic(fid, scope, type, need_layout_info);

        case AST_TYPE_FN_PTR:
            return type_fn_ptr(fid, scope, type);

        case AST_TYPE_TYPEOF:
            return type_typeof(fid, scope, type);

        case AST_TYPE_DECAY:
            return type_decay(fid, scope, type);
        case AST_TYPE_FN_PTR_PART:
            return type_fn_ptr_part(fid, scope, type);
        case AST_TYPE_STRUCT_AT:
            return type_struct_at(fid, scope, type);
        case AST_TYPE_ANON_STRUCT:
            return type_anon_struct(fid, scope, type, need_layout_info);
        case AST_TYPE_STRUCT_APPLY_GENERIC:
            return type_struct_apply_generic(fid, scope, type, need_layout_info);
        case AST_TYPE_INVALID:
            break;
        }

        return OptId<TypeId>{};
    }

    [[nodiscard]] OptId<TypeId> resolve_type(FileId fid, ScopeId scope, const ast_type_t* type) {
        return resolve_type(fid, scope, type, false);
    }

    [[nodiscard]] OptId<TypeId> resolve_type(FileId fid, ScopeId scope,
                                             token_ptr_slice_t id_slice) {
        ast_type_t type = {.type = {},
                           .tag = AST_TYPE_BASE,
                           .canonical_base = &type,
                           .first = id_slice.start[0],
                           .last = id_slice.start[id_slice.len - 1]};
        type.type.base = {.id = id_slice, .mut = false};
        return resolve_type(fid, scope, &type, false);
    }

    [[nodiscard]] OptId<TypeId> decay_type(TypeId tid, Span span = Span::generated()) {
        const Type& type = context.type(context.try_decay(tid));

        // make new type as to update span and remove mut
        return context.emplace_type(type.value, span, false);
    }

    [[nodiscard]] OptId<TypeId> make_anon_struct_type(llvm::SmallVectorImpl<TypeId>& tid_vec,
                                                      bool mut = false,
                                                      Span span = Span::generated()) {
        llvm::SmallVector<DefId> mem_vec{};

        size_t accum{};
        for (TypeId tid : tid_vec) {
            if (const Type& ty = context.type(tid); ty.mut) {
                tid = context.emplace_type(ty.value, ty.span, false);
            }
            const auto sid = context.symbol_id(std::to_string(accum)); // fine cuz sso
            mem_vec.push_back(context.register_compt_def(sid, context.type(tid).span, {},
                                                         DefVariable{.type_id = tid}));
            context.def(mem_vec.back()).member_idx = accum;
            context.def(mem_vec.back()).statik = false;
            ++accum;
        }

        DefId did = context.register_compt_def(
            context.symbol_id<"anonymous struct">(), span, {},
            DefStruct{.scope = context.root_scope(),
                      .ordered_members = context.freeze_id_vec(mem_vec),
                      .contracts = {},
                      .original = {},
                      .maybe_generic_args = {},
                      .anonymous = true});
        context.register_ordered_defs(did, mem_vec);

        def_visitor.visit_as_transparent(did);

        return context.emplace_type(
            TypeStruct{.def_id = did, .gen_args_slice = {}, .anonymous = true}, span, mut);
    }
};

} // namespace hir
#endif // !COMPILER_HIR_TYPE_RESOLVER_HPP
