//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/exec.hpp"
#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/debug_info.hpp"
#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include <optional>
#include <string_view>

namespace codegen {

using namespace hir;

namespace {

struct Place {
    llvm::Value* addr;
    llvm::Type* type;
};

struct WriteResult {
    Place place;
    llvm::Value* value;
};

llvm::Value* lower_value(CodeGen& cg, ExecId eid);

std::optional<Place> lower_place(CodeGen& cg, ExecId eid);

llvm::BasicBlock* detached_block(CodeGen& cg, const char* name) {
    return llvm::BasicBlock::Create(cg.get_llvm_context(), name);
}

void enter_block(CodeGen& cg, llvm::BasicBlock* bb) {
    if (!bb->getParent()) {
        bb->insertInto(cg.get_fn_state().fn);
    }
    cg.get_builder().SetInsertPoint(bb);
}

void continue_in_dead_block(CodeGen& cg) { enter_block(cg, detached_block(cg, "dead")); }

bool lower_into(CodeGen& cg, llvm::BasicBlock* bb, ExecId eid, llvm::BasicBlock* next_bb) {
    enter_block(cg, bb);
    lower_value(cg, eid);
    if (cg.failed()) {
        return false;
    }
    cg.get_builder().CreateBr(next_bb);
    return true;
}

std::optional<builtin_type> exec_builtin(CodeGen& cg, ExecId eid) {
    const auto maybe_tid = cg.get_hir_context().infer_type_from_exec(eid);
    if (maybe_tid.empty()) {
        return {};
    }
    return builtin_of(cg, maybe_tid.as_id());
}

llvm::Value* lower_operand(CodeGen& cg, ExecId eid) {
    llvm::Value* value = lower_value(cg, eid);
    if (!value && !cg.failed()) {
        cg.report_unsupported(eid, "valueless operands");
    }
    return value;
}

llvm::CmpInst::Predicate cmp_predicate(binary_op op, bool is_float, bool is_signed) {
    using P = llvm::CmpInst::Predicate;
    switch (op) {
    case binary_op::greater_than:
        return is_float ? P::FCMP_OGT : is_signed ? P::ICMP_SGT : P::ICMP_UGT;
    case binary_op::less_than:
        return is_float ? P::FCMP_OLT : is_signed ? P::ICMP_SLT : P::ICMP_ULT;
    case binary_op::greater_than_or_equal:
        return is_float ? P::FCMP_OGE : is_signed ? P::ICMP_SGE : P::ICMP_UGE;
    case binary_op::less_than_or_equal:
        return is_float ? P::FCMP_OLE : is_signed ? P::ICMP_SLE : P::ICMP_ULE;
    case binary_op::bool_equal:
        return is_float ? P::FCMP_OEQ : P::ICMP_EQ;
    case binary_op::bool_not_equal:
        return is_float ? P::FCMP_UNE : P::ICMP_NE;
    default:
        std::unreachable();
    }
}

llvm::Value* lower_int_div(CodeGen& cg, bool rem, bool is_signed, llvm::Value* lhs,
                           llvm::Value* rhs) {
    using I = llvm::Instruction;
    auto& b = cg.get_builder();
    auto* ty = llvm::cast<llvm::IntegerType>(lhs->getType());

    cg.emit_trap_if(b.CreateICmpEQ(rhs, llvm::ConstantInt::get(ty, 0)));
    if (!is_signed) {
        return b.CreateBinOp(rem ? I::URem : I::UDiv, lhs, rhs);
    }
    if (const auto* divisor = llvm::dyn_cast<llvm::ConstantInt>(rhs)) {
        if (!divisor->isMinusOne()) {
            return b.CreateBinOp(rem ? I::SRem : I::SDiv, lhs, rhs);
        }
        return rem ? llvm::ConstantInt::get(ty, 0) : b.CreateNeg(lhs);
    }

    llvm::Value* is_neg_one = b.CreateICmpEQ(rhs, llvm::ConstantInt::getSigned(ty, -1));
    llvm::Value* safe_rhs = b.CreateSelect(is_neg_one, llvm::ConstantInt::get(ty, 1), rhs);
    if (rem) {
        return b.CreateSRem(lhs, safe_rhs);
    }
    return b.CreateSelect(is_neg_one, b.CreateNeg(lhs), b.CreateSDiv(lhs, safe_rhs));
}

llvm::Value* lower_shift_amount(CodeGen& cg, llvm::Value* amount) {
    auto* ty = llvm::cast<llvm::IntegerType>(amount->getType());
    return cg.get_builder().CreateAnd(amount, llvm::ConstantInt::get(ty, ty->getBitWidth() - 1));
}

llvm::Value* lower_arith(CodeGen& cg, ExecId eid, binary_op op, builtin_type bt, llvm::Value* lhs,
                         llvm::Value* rhs) {
    using I = llvm::Instruction;
    auto& b = cg.get_builder();
    const bool is_float = builtin_is_float(bt);
    const bool is_signed = builtin_is_signed_int(bt);

    switch (op) {
    case binary_op::plus:
        return b.CreateBinOp(is_float ? I::FAdd : I::Add, lhs, rhs);
    case binary_op::minus:
        return b.CreateBinOp(is_float ? I::FSub : I::Sub, lhs, rhs);
    case binary_op::multiply:
        return b.CreateBinOp(is_float ? I::FMul : I::Mul, lhs, rhs);
    case binary_op::divide:
        return is_float ? b.CreateFDiv(lhs, rhs) : lower_int_div(cg, false, is_signed, lhs, rhs);
    case binary_op::modulo:
        return is_float ? b.CreateFRem(lhs, rhs) : lower_int_div(cg, true, is_signed, lhs, rhs);
    case binary_op::bit_or:
        return b.CreateOr(lhs, rhs);
    case binary_op::bit_and:
        return b.CreateAnd(lhs, rhs);
    case binary_op::bit_xor:
        return b.CreateXor(lhs, rhs);
    case binary_op::left_bitshift:
        return b.CreateShl(lhs, lower_shift_amount(cg, rhs));
    case binary_op::right_shift:
        return b.CreateBinOp(is_signed ? I::AShr : I::LShr, lhs, lower_shift_amount(cg, rhs));
    case binary_op::greater_than:
    case binary_op::less_than:
    case binary_op::greater_than_or_equal:
    case binary_op::less_than_or_equal:
    case binary_op::bool_equal:
    case binary_op::bool_not_equal:
        return b.CreateCmp(cmp_predicate(op, is_float, is_signed), lhs, rhs);
    case binary_op::bool_or:
    case binary_op::bool_and:
    case binary_op::range_exclusive:
    case binary_op::range_inclusive:
        break;
    }
    cg.report_unsupported(eid, "this operator");
    return nullptr;
}

llvm::Value* lower_str_eq(CodeGen& cg, bool negate, llvm::Value* lhs, llvm::Value* rhs) {
    auto& b = cg.get_builder();
    llvm::Value* lhs_len = b.CreateExtractValue(lhs, 1);

    llvm::BasicBlock* start_bb = b.GetInsertBlock();
    llvm::BasicBlock* cmp_bb = detached_block(cg, "str.cmp");
    llvm::BasicBlock* end_bb = detached_block(cg, "str.end");
    b.CreateCondBr(b.CreateICmpEQ(lhs_len, b.CreateExtractValue(rhs, 1)), cmp_bb, end_bb);

    enter_block(cg, cmp_bb);
    llvm::Value* diff = b.CreateCall(
        cg.memcmp_fn(), {b.CreateExtractValue(lhs, 0), b.CreateExtractValue(rhs, 0), lhs_len});
    llvm::Value* bytes_eq = b.CreateICmpEQ(diff, b.getInt32(0));
    b.CreateBr(end_bb);

    enter_block(cg, end_bb);
    llvm::PHINode* eq = b.CreatePHI(b.getInt1Ty(), 2);
    eq->addIncoming(b.getFalse(), start_bb);
    eq->addIncoming(bytes_eq, cmp_bb);
    return negate ? b.CreateNot(eq) : eq;
}

llvm::Value* lower_short_circuit(CodeGen& cg, const ExecBinary& bin) {
    auto& b = cg.get_builder();
    const bool is_and = bin.op == binary_op::bool_and;

    llvm::Value* lhs = lower_operand(cg, bin.lhs);
    if (!lhs) {
        return nullptr;
    }
    llvm::BasicBlock* lhs_end = b.GetInsertBlock();
    llvm::BasicBlock* rhs_bb = detached_block(cg, is_and ? "and.rhs" : "or.rhs");
    llvm::BasicBlock* end_bb = detached_block(cg, is_and ? "and.end" : "or.end");
    b.CreateCondBr(lhs, is_and ? rhs_bb : end_bb, is_and ? end_bb : rhs_bb);

    enter_block(cg, rhs_bb);
    llvm::Value* rhs = lower_operand(cg, bin.rhs);
    if (!rhs) {
        return nullptr;
    }
    llvm::BasicBlock* rhs_end = b.GetInsertBlock();
    b.CreateBr(end_bb);

    enter_block(cg, end_bb);
    llvm::PHINode* result = b.CreatePHI(b.getInt1Ty(), 2);
    result->addIncoming(b.getInt1(!is_and), lhs_end);
    result->addIncoming(rhs, rhs_end);
    return result;
}

llvm::Value* lower_binary(CodeGen& cg, ExecId eid, const ExecBinary& bin) {
    if (bin.op == binary_op::bool_and || bin.op == binary_op::bool_or) {
        return lower_short_circuit(cg, bin);
    }

    llvm::Value* lhs = lower_operand(cg, bin.lhs);
    if (!lhs) {
        return nullptr;
    }
    llvm::Value* rhs = lower_operand(cg, bin.rhs);
    if (!rhs) {
        return nullptr;
    }

    if (lhs->getType()->isPointerTy() && bin_op_is_eq_neq(bin.op)) {
        return cg.get_builder().CreateCmp(cmp_predicate(bin.op, false, false), lhs, rhs);
    }

    const auto bt = exec_builtin(cg, bin.lhs);
    if (!bt.has_value() || bt.value() == builtin_type::nullpointer
        || bt.value() == builtin_type::voidd) {
        cg.report_unsupported(eid, "operators on non-builtin types");
        return nullptr;
    }
    if (bt.value() == builtin_type::str) {
        if (!bin_op_is_eq_neq(bin.op)) {
            cg.report_unsupported(eid, "this `str` operator");
            return nullptr;
        }
        return lower_str_eq(cg, bin.op == binary_op::bool_not_equal, lhs, rhs);
    }
    return lower_arith(cg, eid, bin.op, bt.value(), lhs, rhs);
}

llvm::Value* lower_unary(CodeGen& cg, ExecId eid, const ExecUnary& unary) {
    auto& b = cg.get_builder();
    llvm::Value* operand = lower_operand(cg, unary.operand);
    if (!operand) {
        return nullptr;
    }
    switch (unary.op) {
    case unary_op::plus:
        return operand;
    case unary_op::minus:
        return operand->getType()->isFloatingPointTy() ? b.CreateFNeg(operand)
                                                       : b.CreateNeg(operand);
    case unary_op::bool_not:
    case unary_op::bit_not:
        return b.CreateNot(operand);
    case unary_op::inc:
    case unary_op::dec:
        break;
    }
    cg.report_unsupported(eid, "this unary operator");
    return nullptr;
}

std::optional<WriteResult> lower_assignment(CodeGen& cg, const ExecAssignment& assign) {
    llvm::Value* rhs = lower_operand(cg, assign.rhs);
    if (!rhs) {
        return {};
    }
    const auto place = lower_place(cg, assign.lhs);
    if (!place.has_value()) {
        return {};
    }
    cg.get_builder().CreateStore(rhs, place->addr);
    return WriteResult{.place = place.value(), .value = rhs};
}

std::optional<WriteResult> lower_compound_assignment(CodeGen& cg, ExecId eid,
                                                     const ExecCompoundAssignment& compound) {
    auto& b = cg.get_builder();
    const auto bt = exec_builtin(cg, compound.lhs);
    if (!bt.has_value()) {
        cg.report_unsupported(eid, "compound assignment on non-builtin types");
        return {};
    }
    const auto place = lower_place(cg, compound.lhs);
    if (!place.has_value()) {
        return {};
    }
    llvm::Value* old_value = b.CreateLoad(place->type, place->addr);
    llvm::Value* rhs = lower_operand(cg, compound.rhs);
    if (!rhs) {
        return {};
    }
    llvm::Value* new_value = lower_arith(cg, eid, compound.op, bt.value(), old_value, rhs);
    if (!new_value) {
        return {};
    }
    b.CreateStore(new_value, place->addr);
    return WriteResult{.place = place.value(), .value = compound.yield_old ? old_value : new_value};
}

std::optional<Place> lower_place(CodeGen& cg, ExecId eid) {
    const auto vs = Ovld{
        [&](const ExecVariable& t) -> std::optional<Place> {
            const LocalSlotMap& slots = cg.get_fn_state().local_slots;
            const auto it = slots.find(t.def_id.raw());
            if (it == slots.end()) {
                cg.report_unsupported(eid, "non-local variables");
                return {};
            }
            return Place{.addr = it->second, .type = it->second->getAllocatedType()};
        },
        [&](const ExecMove& t) -> std::optional<Place> { return lower_place(cg, t.exec); },
        [&](const ExecAssignment& t) -> std::optional<Place> {
            const auto result = lower_assignment(cg, t);
            return result.has_value() ? std::optional{result->place} : std::nullopt;
        },
        [&](const ExecCompoundAssignment& t) -> std::optional<Place> {
            if (t.yield_old) {
                cg.report_unsupported(eid, "post-increment and post-decrement as places");
                return {};
            }
            const auto result = lower_compound_assignment(cg, eid, t);
            return result.has_value() ? std::optional{result->place} : std::nullopt;
        },
        [&](const auto&) -> std::optional<Place> {
            cg.report_unsupported(eid, "this kind of place expression");
            return {};
        },
    };
    return cg.get_hir_context().exec(eid).visit(vs);
}

llvm::Value* lower_cast(CodeGen& cg, ExecId eid, const ExecCast& cast) {
    auto& b = cg.get_builder();
    llvm::Value* value = lower_operand(cg, cast.exec);
    if (!value) {
        return nullptr;
    }

    const auto from = exec_builtin(cg, cast.exec);
    const auto to = builtin_of(cg, cast.target_tid);
    if (!from.has_value() || !to.has_value()) {
        if (lower_type(cg, cast.target_tid) == value->getType()) {
            return value;
        }
        cg.report_unsupported(eid, "casts between non-builtin types");
        return nullptr;
    }
    if (from.value() == to.value()) {
        return value;
    }

    llvm::Type* to_ty = lower_builtin_type(cg, to.value());
    const bool from_float = builtin_is_float(from.value());
    const bool to_float = builtin_is_float(to.value());

    if (to.value() == builtin_type::boolean) {
        return from_float ? b.CreateFCmpUNE(value, llvm::ConstantFP::get(value->getType(), 0.0))
                          : b.CreateICmpNE(value, llvm::ConstantInt::get(value->getType(), 0));
    }
    if (from.value() == builtin_type::boolean) {
        return to_float ? b.CreateUIToFP(value, to_ty) : b.CreateZExt(value, to_ty);
    }
    if (from_float && to_float) {
        return b.CreateFPCast(value, to_ty);
    }
    if (from_float) {
        const auto sat = builtin_is_signed_int(to.value()) ? llvm::Intrinsic::fptosi_sat
                                                           : llvm::Intrinsic::fptoui_sat;
        return b.CreateIntrinsic(sat, {to_ty, value->getType()}, {value});
    }
    if (to_float) {
        return builtin_is_signed_int(from.value()) ? b.CreateSIToFP(value, to_ty)
                                                   : b.CreateUIToFP(value, to_ty);
    }
    return b.CreateIntCast(value, to_ty, builtin_is_signed_int(from.value()));
}

llvm::Value* lower_ternary(CodeGen& cg, ExecId eid, const ExecTernaryIf& ternary) {
    auto& b = cg.get_builder();

    llvm::Type* result_ty = nullptr;
    if (ternary.result_tid.has_value()) {
        result_ty = lower_type(cg, ternary.result_tid.as_id());
        if (!result_ty) {
            cg.report_unsupported(eid, "ternaries of this type");
            return nullptr;
        }
        if (result_ty->isVoidTy()) {
            result_ty = nullptr;
        }
    }

    llvm::Value* cond = lower_operand(cg, ternary.condition);
    if (!cond) {
        return nullptr;
    }
    llvm::BasicBlock* end_bb = detached_block(cg, "tif.end");
    llvm::BasicBlock* arm_bbs[2] = {detached_block(cg, "tif.then"), detached_block(cg, "tif.else")};
    const ExecId arm_eids[2] = {ternary.then_value, ternary.else_value};
    llvm::Value* arm_values[2] = {};
    b.CreateCondBr(cond, arm_bbs[0], arm_bbs[1]);

    for (auto i = 0u; i < 2; ++i) {
        enter_block(cg, arm_bbs[i]);
        arm_values[i] = result_ty ? lower_operand(cg, arm_eids[i]) : lower_value(cg, arm_eids[i]);
        if (cg.failed()) {
            return nullptr;
        }
        if (result_ty && arm_values[i]->getType() != result_ty) {
            cg.report_unsupported(arm_eids[i],
                                  "ternary arms whose type differs from the ternary's");
            return nullptr;
        }
        arm_bbs[i] = b.GetInsertBlock();
        b.CreateBr(end_bb);
    }

    enter_block(cg, end_bb);
    if (!result_ty) {
        return nullptr;
    }
    llvm::PHINode* result = b.CreatePHI(result_ty, 2);
    result->addIncoming(arm_values[0], arm_bbs[0]);
    result->addIncoming(arm_values[1], arm_bbs[1]);
    return result;
}

llvm::Value* lower_block(CodeGen& cg, ExecId eid, const ExecBlock& block) {
    Context& ctx = cg.get_hir_context();
    const Block& hir_block = ctx.block(block.block_id);
    push_debug_scope(cg, ctx.exec(eid).span, hir_block.defs);
    for (const auto eidx : hir_block.execs) {
        lower_value(cg, ctx.exec_id(eidx));
        if (cg.failed()) {
            break;
        }
    }
    pop_debug_scope(cg);
    return nullptr;
}

llvm::Value* lower_branch(CodeGen& cg, const ExecBranch& branch) {
    llvm::Value* cond = lower_operand(cg, branch.condition);
    if (!cond) {
        return nullptr;
    }
    llvm::BasicBlock* then_bb = detached_block(cg, "if.then");
    llvm::BasicBlock* else_bb
        = branch.else_block.has_value() ? detached_block(cg, "if.else") : nullptr;
    llvm::BasicBlock* end_bb = detached_block(cg, "if.end");
    cg.get_builder().CreateCondBr(cond, then_bb, else_bb ? else_bb : end_bb);

    if (!lower_into(cg, then_bb, branch.then_block, end_bb)
        || (else_bb && !lower_into(cg, else_bb, branch.else_block.as_id(), end_bb))) {
        return nullptr;
    }
    enter_block(cg, end_bb);
    return nullptr;
}

llvm::Value* lower_loop(CodeGen& cg, ExecId eid, const ExecLoop& loop) {
    auto& b = cg.get_builder();
    FnState& state = cg.get_fn_state();

    llvm::BasicBlock* cond_bb = detached_block(cg, "loop.cond");
    llvm::BasicBlock* body_bb = detached_block(cg, "loop.body");
    llvm::BasicBlock* update_bb
        = loop.update.has_value() ? detached_block(cg, "loop.update") : nullptr;
    llvm::BasicBlock* end_bb = detached_block(cg, "loop.end");
    llvm::BasicBlock* continue_bb = update_bb ? update_bb : cond_bb;

    b.CreateBr(cond_bb);
    enter_block(cg, cond_bb);
    if (loop.condition.has_value()) {
        llvm::Value* cond = lower_operand(cg, loop.condition.as_id());
        if (!cond) {
            return nullptr;
        }
        b.CreateCondBr(cond, body_bb, end_bb);
    } else {
        b.CreateBr(body_bb);
    }

    state.loops.push_back(LoopTargets{.loop = eid, .continue_bb = continue_bb, .break_bb = end_bb});
    const bool body_ok = lower_into(cg, body_bb, loop.body, continue_bb);
    state.loops.pop_back();
    if (!body_ok || (update_bb && !lower_into(cg, update_bb, loop.update.as_id(), cond_bb))) {
        return nullptr;
    }
    enter_block(cg, end_bb);
    return nullptr;
}

llvm::Value* lower_jump(CodeGen& cg, ExecId eid, const ExecJump& jump) {
    const auto& loops = cg.get_fn_state().loops;
    for (auto it = loops.rbegin(); it != loops.rend(); ++it) {
        if (it->loop == jump.block) {
            cg.get_builder().CreateBr(jump.spot == jump_spot::start ? it->continue_bb
                                                                    : it->break_bb);
            continue_in_dead_block(cg);
            return nullptr;
        }
    }
    cg.report_unsupported(eid, "jumps that do not target a loop");
    return nullptr;
}

llvm::Value* lower_return(CodeGen& cg, const ExecReturn& ret) {
    auto& b = cg.get_builder();
    llvm::Value* value = nullptr;
    if (ret.return_value.has_value()) {
        value = lower_value(cg, ret.return_value.as_id());
        if (cg.failed()) {
            return nullptr;
        }
    }
    if (!value && cg.get_fn_state().is_entry_main) {
        value = b.getInt32(0);
    }
    if (value) {
        b.CreateRet(value);
    } else {
        b.CreateRetVoid();
    }
    continue_in_dead_block(cg);
    return nullptr;
}

llvm::Value* lower_variable(CodeGen& cg, ExecId eid, const ExecVariable& var) {
    const Def& def = cg.get_hir_context().def(var.def_id);
    if (def.compt && def.holds<DefVariable>()) {
        const auto compt_value = def.as<DefVariable>().compt_value;
        if (compt_value.has_value()) {
            return lower_value(cg, compt_value.as_id());
        }
    }
    const auto place = lower_place(cg, eid);
    if (!place.has_value()) {
        return nullptr;
    }
    return cg.get_builder().CreateLoad(place->type, place->addr);
}

llvm::Value* lower_builtin_access(CodeGen& cg, ExecId eid, const ExecBuiltinAccess& access) {
    if (access.kind != builtin_access::str_ptr && access.kind != builtin_access::str_len) {
        cg.report_unsupported(eid, "this builtin access");
        return nullptr;
    }
    llvm::Value* from = lower_operand(cg, access.from);
    if (!from) {
        return nullptr;
    }
    return cg.get_builder().CreateExtractValue(from,
                                               access.kind == builtin_access::str_ptr ? 0 : 1);
}

llvm::Value* lower_value_impl(CodeGen& cg, ExecId eid) {
    const auto unsupported = [&cg, eid](std::string_view what) -> llvm::Value* {
        cg.report_unsupported(eid, what);
        return nullptr;
    };

    const auto vs = Ovld{
        [&](const ExecComptConstant& t) -> llvm::Value* {
            return t.type_builtin() == builtin_type::voidd ? nullptr : lower_compt_constant(cg, t);
        },
        [&](const ExecVariable& t) -> llvm::Value* { return lower_variable(cg, eid, t); },
        [&](const ExecMove& t) -> llvm::Value* { return lower_value(cg, t.exec); },
        [&](const ExecAssignment& t) -> llvm::Value* {
            const auto result = lower_assignment(cg, t);
            return result.has_value() ? result->value : nullptr;
        },
        [&](const ExecCompoundAssignment& t) -> llvm::Value* {
            const auto result = lower_compound_assignment(cg, eid, t);
            return result.has_value() ? result->value : nullptr;
        },
        [&](const ExecBinary& t) -> llvm::Value* { return lower_binary(cg, eid, t); },
        [&](const ExecUnary& t) -> llvm::Value* { return lower_unary(cg, eid, t); },
        [&](const ExecCast& t) -> llvm::Value* { return lower_cast(cg, eid, t); },
        [&](const ExecTernaryIf& t) -> llvm::Value* { return lower_ternary(cg, eid, t); },
        [&](const ExecBlock& t) -> llvm::Value* { return lower_block(cg, eid, t); },
        [&](const ExecBranch& t) -> llvm::Value* { return lower_branch(cg, t); },
        [&](const ExecLoop& t) -> llvm::Value* { return lower_loop(cg, eid, t); },
        [&](const ExecJump& t) -> llvm::Value* { return lower_jump(cg, eid, t); },
        [&](const ExecReturn& t) -> llvm::Value* { return lower_return(cg, t); },
        [&](const ExecBuiltinAccess& t) -> llvm::Value* {
            return lower_builtin_access(cg, eid, t);
        },
        [&](const ExecYield&) -> llvm::Value* { return unsupported("`yield`"); },
        [&](const ExecUnionInit&) -> llvm::Value* { return unsupported("union inits"); },
        [&](const ExecVariantInit&) -> llvm::Value* { return unsupported("variant inits"); },
        [&](const ExecVariantFieldInit&) -> llvm::Value* {
            return unsupported("variant field inits");
        },
        [&](const ExecStructInit&) -> llvm::Value* { return unsupported("struct inits"); },
        [&](const ExecListLiteral&) -> llvm::Value* { return unsupported("list literals"); },
        [&](const ExecMemberAccess&) -> llvm::Value* { return unsupported("member access"); },
        [&](const ExecSubscript&) -> llvm::Value* { return unsupported("subscripts"); },
        [&](const ExecFnCall&) -> llvm::Value* { return unsupported("function calls"); },
        [&](const ExecFnPtr&) -> llvm::Value* { return unsupported("function pointers"); },
        [&](const ExecBorrow&) -> llvm::Value* { return unsupported("borrows"); },
        [&](const ExecAddrOf&) -> llvm::Value* { return unsupported("taking addresses"); },
        [&](const ExecDeref&) -> llvm::Value* { return unsupported("dereferences"); },
        [&](const ExecMatch&) -> llvm::Value* { return unsupported("`match`"); },
        [&](const ExecMatchBranch&) -> llvm::Value* { return unsupported("`match` branches"); },
        [&](const ExecRange&) -> llvm::Value* { return unsupported("ranges"); },
    };
    return cg.get_hir_context().exec(eid).visit(vs);
}

llvm::Value* lower_value(CodeGen& cg, ExecId eid) {
    if (!cg.emitting_debug_info()) {
        return lower_value_impl(cg, eid);
    }
    auto& b = cg.get_builder();
    const llvm::DebugLoc outer_loc = b.getCurrentDebugLocation();
    set_debug_loc(cg, cg.get_hir_context().exec(eid).span);
    llvm::Value* value = lower_value_impl(cg, eid);
    b.SetCurrentDebugLocation(outer_loc);
    return value;
}

} // namespace

void lower_function(CodeGen& cg, DefId did, bool is_entry_main) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();

    const Def& def = ctx.def(did);
    if (!def.holds<DefFunction>() || def.compt || def.generic) {
        return;
    }
    const DefFunction& fn_def = def.as<DefFunction>();
    if (fn_def.body.empty()) {
        return;
    }
    for (const auto pidx : fn_def.params) {
        if (ctx.def(pidx).compt) {
            return;
        }
    }

    llvm::SmallVector<llvm::Type*, 8> param_tys;
    for (auto i = 0u; i < fn_def.param_types.len(); ++i) {
        llvm::Type* ty = lower_type(cg, ctx.type_id(fn_def.param_types.get(i)));
        if (!ty || ty->isVoidTy()) {
            cg.report_unsupported_def(ctx.def_id(fn_def.params.get(i)), "parameters of this type");
            return;
        }
        param_tys.push_back(ty);
    }

    llvm::Type* ret_ty = is_entry_main ? b.getInt32Ty() : b.getVoidTy();
    if (fn_def.return_type.has_value()) {
        ret_ty = lower_type(cg, fn_def.return_type.as_id());
        if (!ret_ty) {
            cg.report_unsupported_def(did, "this return type");
            return;
        }
    }

    auto* fn = llvm::Function::Create(llvm::FunctionType::get(ret_ty, param_tys, false),
                                      is_entry_main || def.pub ? llvm::Function::ExternalLinkage
                                                               : llvm::Function::InternalLinkage,
                                      cg.symbol_ref(def.name), cg.get_llvm_mod());

    FnState& state = cg.get_fn_state();
    state.reset(fn, is_entry_main, fn_def.params.len() + fn_def.locals.len());
    begin_fn_debug_info(cg, did, fn);
    enter_block(cg, llvm::BasicBlock::Create(cg.get_llvm_context(), "entry", fn));

    for (auto i = 0u; i < fn_def.params.len(); ++i) {
        const DefId param_did = ctx.def_id(fn_def.params.get(i));
        llvm::Argument* arg = fn->getArg(i);
        arg->setName(cg.symbol_ref(ctx.def(param_did).name));
        llvm::AllocaInst* slot = b.CreateAlloca(arg->getType(), nullptr, arg->getName() + ".addr");
        b.CreateStore(arg, slot);
        state.local_slots[param_did.raw()] = slot;
        declare_param_debug_info(cg, param_did, i + 1, slot);
    }

    for (const auto lidx : fn_def.locals) {
        const DefId local_did = ctx.def_id(lidx);
        const Def& local = ctx.def(local_did);
        if (!local.holds<DefVariable>()) {
            continue;
        }
        llvm::Type* ty = lower_type(cg, local.as<DefVariable>().type_id);
        if (!ty) {
            cg.report_unsupported_def(local_did, "locals of this type");
            return;
        }
        if (!ty->isVoidTy()) {
            state.local_slots[local_did.raw()]
                = b.CreateAlloca(ty, nullptr, cg.symbol_ref(local.name));
        }
    }

    lower_value(cg, fn_def.body.as_id());
    if (cg.failed()) {
        return;
    }

    if (is_entry_main && fn_def.return_type.empty()) {
        b.CreateRet(b.getInt32(0));
    } else if (ret_ty->isVoidTy()) {
        b.CreateRetVoid();
    } else {
        b.CreateUnreachable();
    }
}

} // namespace codegen
