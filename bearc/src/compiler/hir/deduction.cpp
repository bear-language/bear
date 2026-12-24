//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/deduction.hpp"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/expr_solver.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/run_time_solver.hpp"
#include "compiler/hir/type_resolver.hpp"
#include <iostream>

namespace hir {

[[nodiscard]] OptId<GenericArgId> deduction_step_helper(Context& context, DefVisitor& def_visitor,
                                                        TypeId tid, DeductionStep step) {
    TypeId curr = tid;
    while (step.depth) {
        const auto& ty = context.type(curr);
        if (ty.try_inner().empty()) {
            // we're at the canonical base
            break;
        }
        curr = ty.try_inner().as_id();
        --step.depth;
    }
    if (step.next.empty()) {
        if (step.sub_idx != DeductionStep::ARRAY_LEN) {
            return context.emplace_generic_arg(curr);
        }
        const Type& arr_ty = context.type(curr);
        if (step.depth || !arr_ty.holds<TypeArr>()) {
            return {};
        }
        const std::optional<ExecConst> maybe_len
            = ExecConst{ConstantValue{static_cast<uint64_t>(arr_ty.as<TypeArr>().canonical_size)}}
                  .try_down_convert_to(context.builtin_usize_type());
        if (!maybe_len.has_value()) {
            return {};
        }
        return context.emplace_generic_arg(
            context.emplace_compt_exec(maybe_len.value(), arr_ty.span));
    }

    const auto try_nested_generic_arg
        = [&context, &def_visitor,
           &step] [[nodiscard]] (GenericArgIdSliceId gen_args_slice_id) -> OptId<GenericArgId> {
        const auto args = context.gen_arg_id_slice(gen_args_slice_id);
        if (step.sub_idx >= args.len()) {
            return {};
        }
        const GenericArgId arg_id = context.gen_arg_id(args.get(step.sub_idx));
        const GenericArg arg = context.gen_arg(arg_id);
        const DeductionStep next = context.deduction_step(step.next.as_id());
        if (arg.holds<ExecId>()) {
            if (next.next.empty() && next.depth == 0 && next.sub_idx == 0) {
                return arg_id;
            }
            return {};
        }
        return deduction_step_helper(context, def_visitor, arg.as<TypeId>(), next);
    };

    const auto gen_args_of = [&context](DefId did, OptId<GenericArgIdSliceId> maybe_slice) {
        return maybe_slice.has_value() ? maybe_slice : context.search_for_gen_args_for_def(did);
    };

    if (step.depth) {
        return {};
    }
    if (step.contract.has_value()) {
        const auto maybe_args
            = context.try_contract_gen_args(def_visitor, curr, step.contract.as_id());
        return maybe_args.has_value() ? try_nested_generic_arg(maybe_args.as_id())
                                      : OptId<GenericArgId>{};
    }
    const auto& ty = context.type(curr);
    if (ty.template holds<TypeStruct>()) {
        const auto t = ty.template as<TypeStruct>();
        if (const auto maybe_args = gen_args_of(t.def_id, t.gen_args_slice)) {
            return try_nested_generic_arg(maybe_args.as_id());
        }
    }
    if (ty.template holds<TypeVariant>()) {
        const auto t = ty.template as<TypeVariant>();
        if (const auto maybe_args = gen_args_of(t.def_id, t.gen_args_slice)) {
            return try_nested_generic_arg(maybe_args.as_id());
        }
    }
    if (ty.template holds<TypeStruct>() && ty.template as<TypeStruct>().anonymous) {
        const auto t = ty.template as<TypeStruct>();
        if (step.sub_idx >= context.def(t.def_id).template as<DefStruct>().ordered_members.len()) {
            return {};
        }
        const auto sub_tid
            = context
                  .def(context.def(t.def_id).template as<DefStruct>().ordered_members.get(
                      step.sub_idx))
                  .as<DefVariable>()
                  .type_id;

        return deduction_step_helper(context, def_visitor, sub_tid,
                                     context.deduction_step(step.next.as_id()));
    }
    if (ty.template holds<TypeFnPtr>()) {
        TypeFnPtr tfnp = ty.as<TypeFnPtr>();
        if (step.sub_idx == DeductionStep::RETURN_TYPE) {
            const TypeId return_tid = tfnp.return_type.has_value()
                                          ? tfnp.return_type.as_id()
                                          : context.type_for_builtin(builtin_type::voidd);
            return deduction_step_helper(context, def_visitor, return_tid,
                                         context.deduction_step(step.next.as_id()));
        }
        if (step.pack) {
            if (step.sub_idx > tfnp.param_types.len()) {
                return {};
            }
            llvm::SmallVector<TypeId, 8> rest{};
            for (HirSize i = step.sub_idx; i < tfnp.param_types.len(); ++i) {
                rest.push_back(context.type_id(tfnp.param_types.get(i)));
            }
            const auto maybe_tuple_tid
                = TypeResolver{context, def_visitor}.make_anon_struct_type(rest);
            if (maybe_tuple_tid.empty()) {
                return {};
            }
            return deduction_step_helper(context, def_visitor, maybe_tuple_tid.as_id(),
                                         context.deduction_step(step.next.as_id()));
        }
        if (step.sub_idx >= tfnp.param_types.len()) {
            return {};
        }
        const auto sub_tid = context.type_id(tfnp.param_types.get(step.sub_idx));
        return deduction_step_helper(context, def_visitor, sub_tid,
                                     context.deduction_step(step.next.as_id()));
    }

    return {};
}

[[nodiscard]] const ast_stmt_t* try_unravel_instance_fields(const ast_stmt_t* stmt) {
    while (stmt) {
        switch (stmt->type) {
        case AST_STMT_VAR_DECL:
        case AST_STMT_VAR_INIT_DECL:
            return stmt;
        case AST_STMT_VISIBILITY_MODIFIER:
            stmt = stmt->stmt.vis_modifier.stmt;
            break;
        case AST_STMT_ALIGNAS_MODIFIER:
            stmt = stmt->stmt.alignaz.inner;
            break;
        case AST_STMT_MAYBE_ZERO_SIZED_MODIFIER:
            stmt = stmt->stmt.maybe_zero_sized_modifier.stmt;
            break;
        default:
            return nullptr;
        }
    }
    return nullptr;
}

[[nodiscard]] static OptId<GenericArgId>
try_generic_arg_from_step(Context& context, DefVisitor& def_visitor, DeductionStep step,
                          llvm::ArrayRef<OptId<TypeId>> tids_by_order_idx,
                          llvm::ArrayRef<OptId<ExecId>> eids_by_order_idx) {
    if (step.sub_idx == DeductionStep::ARG_VALUE) {
        if (step.order_idx >= eids_by_order_idx.size() || eids_by_order_idx[step.order_idx].empty()
            || !context.exec(eids_by_order_idx[step.order_idx].as_id()).compt) {
            return {};
        }
        return context.emplace_generic_arg(eids_by_order_idx[step.order_idx].as_id());
    }
    if (step.order_idx >= tids_by_order_idx.size() || tids_by_order_idx[step.order_idx].empty()) {
        return {};
    }
    return deduction_step_helper(context, def_visitor, tids_by_order_idx[step.order_idx].as_id(),
                                 step);
}

[[nodiscard]] OptId<GenericArgIdSliceId>
try_generic_args_from_deduction_guide(Context& context, DefVisitor& def_visitor,
                                      DeductionGuideId guide_id,
                                      llvm::ArrayRef<OptId<TypeId>> tids_by_order_idx,
                                      llvm::ArrayRef<OptId<ExecId>> eids_by_order_idx) {
    llvm::SmallVector<GenericArgId> gen_args{};

    const IdSlice<DeductionStepId> guide = context.deduction_guide(guide_id);

    for (const auto step_idx : guide) {
        const auto maybe_arg
            = try_generic_arg_from_step(context, def_visitor, context.deduction_step(step_idx),
                                        tids_by_order_idx, eids_by_order_idx);
        if (maybe_arg.empty()) {
            return {};
        }
        gen_args.push_back(maybe_arg.as_id());
    }

    return context.emplace_generic_arg_id_slice(context.freeze_id_vec(gen_args));
}

llvm::SmallVector<OptId<DeductionStepId>>
deduction_steps_by_arg(Context& context, DeductionGuideId guide_id, HirSize arg_cnt) {
    llvm::SmallVector<OptId<DeductionStepId>> steps{};
    for (const auto step_idx : context.deduction_guide(guide_id)) {
        const HirSize i = context.deduction_step(step_idx).order_idx;
        if (i >= arg_cnt) {
            continue;
        }
        if (i >= steps.size()) {
            steps.resize(i + 1);
        }
        if (steps[i].empty()) {
            steps[i] = context.deduction_step_id(step_idx);
        }
    }
    return steps;
}

OptTombId<TypeId> try_param_type_mid_deduction(Context& context, DefVisitor& def_visitor,
                                               DefId generic_did, DeductionGuideId guide_id,
                                               IdSlice<GenericArgId> explicit_args,
                                               const ast_type_t* type,
                                               llvm::ArrayRef<OptId<TypeId>> tids_by_order_idx,
                                               llvm::ArrayRef<OptId<ExecId>> eids_by_order_idx) {
    const Def& def = context.def(generic_did);
    const ScopeId scope = context.make_small_scope(context.containing_scope(generic_did), def.span);
    const IdSlice<DeductionStepId> guide = context.deduction_guide(guide_id);
    const auto params = context.try_generic_params_for_def(generic_did).value();

    llvm::SmallVector<SymbolId> unknown{};
    for (HirSize i = 0; i < params.len(); ++i) {
        const HirSize step_idx = i - explicit_args.len(); // wraps for explicit args
        const GenericParam param = context.gen_param(params.get(i));
        const auto maybe_arg
            = i < explicit_args.len()
                  ? OptId<GenericArgId>{context.gen_arg_id(explicit_args.get(i))}
              : step_idx < guide.len()
                  ? try_generic_arg_from_step(context, def_visitor,
                                              context.deduction_step(guide.get(step_idx)),
                                              tids_by_order_idx, eids_by_order_idx)
                  : OptId<GenericArgId>{};
        if (maybe_arg.has_value()
            && context.gen_arg(maybe_arg.as_id()).holds<TypeId>()
                   == param.holds<GenericParamType>()) {
            context.insert_gen_arg_into_scope(param, context.gen_arg(maybe_arg.as_id()),
                                              generic_did, scope);
        } else {
            unknown.push_back(param.name);
        }
    }
    // the struct's own scope isn't there until it's instantiated
    if (def.holds<DefGenericStruct>()) {
        unknown.push_back(context.symbol_id<"Self">());
        llvm::append_range(unknown,
                           llvm::make_first_range(context.deftypes_in_struct(generic_did)));
    }
    if (context.type_mentions_any(type, unknown)) {
        return {};
    }
    return OptTombId<TypeId>::or_tomb(
        TypeResolver{context, def_visitor}.resolve_type(def.span.file_id, scope, type));
}

} // namespace hir
