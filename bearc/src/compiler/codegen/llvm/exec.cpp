//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/exec.hpp"
#include "compiler/codegen/llvm/c_abi.hpp"
#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/debug_info.hpp"
#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/generic.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/MDBuilder.h"
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

namespace codegen {

using namespace hir;

namespace {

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

llvm::ArrayType* array_type_of(CodeGen& cg, ExecId eid) {
    const auto maybe_tid = cg.get_hir_context().infer_type_from_exec(eid);
    return maybe_tid.has_value()
               ? llvm::dyn_cast_or_null<llvm::ArrayType>(lower_type(cg, maybe_tid.as_id()))
               : nullptr;
}

std::optional<LoweredStruct> struct_of(CodeGen& cg, ExecId eid) {
    Context& ctx = cg.get_hir_context();
    const auto maybe_tid = ctx.infer_type_from_exec(eid);
    const LoweredStruct* lowered
        = maybe_tid.has_value() && ctx.type(maybe_tid.as_id()).holds<TypeStruct>()
              ? lower_struct(cg, maybe_tid.as_id())
              : nullptr;
    if (!lowered) {
        cg.report_unsupported(eid, "structs of this type");
        return {};
    }
    return *lowered;
}

struct VariantInfo {
    DefId did;
    llvm::StructType* type;
    uint64_t discrim_offset;
    llvm::Type* discrim_ty;
};

std::optional<VariantInfo> variant_of(CodeGen& cg, ExecId eid) {
    Context& ctx = cg.get_hir_context();
    if (const auto maybe_tid = ctx.infer_type_from_exec(eid); maybe_tid.has_value()) {
        const TypeId tid = strip_deftypes(cg, maybe_tid.as_id());
        if (ctx.type(tid).holds<TypeVariant>()) {
            if (llvm::StructType* ty = lower_variant(cg, tid)) {
                const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
                return VariantInfo{.did = ctx.type(tid).as<TypeVariant>().def_id,
                                   .type = ty,
                                   .discrim_offset = dl.getStructLayout(ty)->getElementOffset(1),
                                   .discrim_ty = ty->getElementType(1)};
            }
        }
    }
    cg.report_unsupported(eid, "variants of this type");
    return {};
}

/// byte offsets of a variant field's members, from the start of the variant
llvm::SmallVector<uint64_t, 4> variant_field_offsets(CodeGen& cg, DefId field_did) {
    Context& ctx = cg.get_hir_context();
    llvm::SmallVector<uint64_t, 4> offsets;
    for (const auto oidx : ctx.offset_slice(ctx.offset_slice_for_def(field_did).as_id())) {
        offsets.push_back(ctx.offset(oidx).raw());
    }
    return offsets;
}

std::optional<uint64_t> variant_member_offset(CodeGen& cg, DefId variant_did, DefId member_did) {
    Context& ctx = cg.get_hir_context();
    const auto fields = ctx.ordered_defs_for(variant_did);
    for (HirSize f = 0; f < fields.len(); ++f) {
        const DefId field_did = ctx.def_id(fields.get(f));
        const auto members = ctx.def(field_did).as<DefVariantField>().members;
        for (HirSize m = 0; m < members.len(); ++m) {
            if (ctx.def_id(members.get(m)) == member_did) {
                return variant_field_offsets(cg, field_did)[m];
            }
        }
    }
    return {};
}

llvm::Value* byte_offset(CodeGen& cg, llvm::Value* addr, uint64_t offset) {
    auto& b = cg.get_builder();
    return offset ? b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), addr, offset) : addr;
}

llvm::Value* lower_address_of(CodeGen& cg, ExecId inner, bool mut);

llvm::Value* lower_operand(CodeGen& cg, ExecId eid);

/// address of an aggregate (struct, union, or variant) value
llvm::Value* aggregate_addr(CodeGen& cg, ExecId eid) {
    return cg.get_hir_context().is_lvalue(eid) ? lower_address_of(cg, eid, false)
                                               : lower_operand(cg, eid);
}

llvm::Value* load_discriminant(CodeGen& cg, const VariantInfo& variant, llvm::Value* addr) {
    llvm::LoadInst* load = cg.get_builder().CreateLoad(
        variant.discrim_ty, byte_offset(cg, addr, variant.discrim_offset));
    // only ever one of the fields' indices
    const auto field_cnt = cg.get_hir_context().ordered_defs_for(variant.did).len();
    load->setMetadata(llvm::LLVMContext::MD_range,
                      llvm::MDBuilder{cg.get_llvm_context()}.createRange(
                          llvm::APInt{variant.discrim_ty->getIntegerBitWidth(), 0},
                          llvm::APInt{variant.discrim_ty->getIntegerBitWidth(), field_cnt}));
    return load;
}

llvm::Type* mem_type_of(CodeGen& cg, ExecId eid) {
    const auto maybe_tid = cg.get_hir_context().infer_type_from_exec(eid);
    llvm::Type* ty = maybe_tid.has_value() ? lower_type(cg, maybe_tid.as_id()) : nullptr;
    return ty && is_mem_type(ty) ? ty : nullptr;
}

void store_value(CodeGen& cg, llvm::Value* value, Place place) {
    if (!is_mem_type(place.type)) {
        cg.get_builder().CreateStore(value, place.addr);
        return;
    }
    // a zero-sized member's address is shared with the rest of its struct
    if (is_empty_type(cg, place.type)) {
        return;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::Align align = dl.getABITypeAlign(place.type);
    cg.get_builder().CreateMemCpy(place.addr, align, value, align, dl.getTypeAllocSize(place.type));
}

llvm::AllocaInst* materialize(CodeGen& cg, llvm::Value* value, llvm::Type* ty) {
    llvm::BasicBlock& entry = cg.get_fn_state().fn->getEntryBlock();
    llvm::AllocaInst* slot
        = llvm::IRBuilder<>{&entry, entry.getFirstInsertionPt()}.CreateAlloca(ty);
    slot->setAlignment(storage_align(cg, ty));
    if (value) {
        store_value(cg, value, Place{.addr = slot, .type = ty});
    }
    return slot;
}

llvm::Value* make_pair(CodeGen& cg, llvm::Value* first, llvm::Value* second) {
    auto& b = cg.get_builder();
    auto* ty = llvm::StructType::get(cg.get_llvm_context(), {first->getType(), second->getType()});
    return b.CreateInsertValue(b.CreateInsertValue(llvm::PoisonValue::get(ty), first, 0), second,
                               1);
}

void emit_null_panic(CodeGen& cg, llvm::Value* ptr, std::string_view msg, Span span) {
    cg.emit_panic_if(cg.get_builder().CreateIsNull(ptr), rt_panic::msg,
                     {cg.get_builder().getInt32(msg.size()),
                      cg.str_global_for(cg.get_hir_context().symbol_id(msg))},
                     span);
}

void emit_null_check(CodeGen& cg, ExecId eid, llvm::Value* ptr) {
    emit_null_panic(cg, ptr, "null pointer dereference", cg.get_hir_context().exec(eid).span);
}

llvm::Value* lower_operand(CodeGen& cg, ExecId eid) {
    llvm::Value* value = lower_value(cg, eid);
    if (!value && !cg.failed()) {
        if (exec_builtin(cg, eid) == builtin_type::voidd) {
            return cg.get_builder().getInt8(0);
        }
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

llvm::Value* lower_ptr_offset(CodeGen& cg, ExecId eid, binary_op op, ExecId ptr_eid,
                              ExecId offset_eid, llvm::Value* ptr, llvm::Value* offset) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    const auto maybe_ptr_tid = ctx.infer_type_from_exec(ptr_eid);
    const auto offset_bt = exec_builtin(cg, offset_eid);
    const Type* ptr_ty = maybe_ptr_tid.has_value()
                             ? &ctx.type(strip_deftypes(cg, maybe_ptr_tid.as_id()))
                             : nullptr;
    llvm::Type* pointee_ty = ptr_ty && ptr_ty->holds<TypePtr>()
                                 ? lower_type(cg, ptr_ty->as<TypePtr>().inner)
                                 : nullptr;
    if (!pointee_ty || pointee_ty->isVoidTy() || !offset_bt.has_value()
        || !offset->getType()->isIntegerTy()) {
        cg.report_unsupported(eid, "this pointer arithmetic");
        return nullptr;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    llvm::Value* index = b.CreateIntCast(offset, dl.getIndexType(ptr->getType()),
                                         builtin_is_signed_int(offset_bt.value()));
    if (op == binary_op::minus) {
        index = b.CreateNeg(index);
    }
    return b.CreateGEP(b.getInt8Ty(), ptr, index);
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
    if (lhs->getType()->isPointerTy()
        && (bin.op == binary_op::plus || bin.op == binary_op::minus)) {
        return lower_ptr_offset(cg, eid, bin.op, bin.lhs, bin.rhs, lhs, rhs);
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

llvm::Function* function_for(CodeGen& cg, DefId did);

void store_drop_flag(CodeGen& cg, OptId<DefId> flag, bool value) {
    if (flag.has_value()) {
        cg.get_builder().CreateStore(
            cg.get_builder().getInt1(value),
            cg.get_fn_state().local_slots.find(flag.as_id().raw())->second.addr);
    }
}

bool lower_drop_old(CodeGen& cg, const ExecAssignment& assign, llvm::Value* addr) {
    auto& b = cg.get_builder();
    llvm::Function* glue = function_for(cg, assign.drop_old_glue.as_id());
    if (!glue) {
        return false;
    }
    if (assign.drop_flag.empty()) {
        b.CreateCall(glue, {addr});
        return true;
    }
    llvm::BasicBlock* drop_bb = detached_block(cg, "drop.old");
    llvm::BasicBlock* end_bb = detached_block(cg, "drop.end");
    b.CreateCondBr(
        b.CreateLoad(
            b.getInt1Ty(),
            cg.get_fn_state().local_slots.find(assign.drop_flag.as_id().raw())->second.addr),
        drop_bb, end_bb);
    enter_block(cg, drop_bb);
    b.CreateCall(glue, {addr});
    b.CreateBr(end_bb);
    enter_block(cg, end_bb);
    return true;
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
    if (assign.drop_old_glue.has_value() && !lower_drop_old(cg, assign, place->addr)) {
        return {};
    }
    store_value(cg, rhs, place.value());
    store_drop_flag(cg, assign.drop_flag, true);
    return WriteResult{.place = place.value(),
                       .value = is_mem_type(place->type) ? place->addr : rhs};
}

std::optional<WriteResult> lower_compound_assignment(CodeGen& cg, ExecId eid,
                                                     const ExecCompoundAssignment& compound) {
    auto& b = cg.get_builder();
    const auto bt = exec_builtin(cg, compound.lhs);
    const bool ptr_offset
        = !bt.has_value() && (compound.op == binary_op::plus || compound.op == binary_op::minus);
    if (!bt.has_value() && !ptr_offset) {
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
    llvm::Value* new_value
        = ptr_offset
              ? lower_ptr_offset(cg, eid, compound.op, compound.lhs, compound.rhs, old_value, rhs)
              : lower_arith(cg, eid, compound.op, bt.value(), old_value, rhs);
    if (!new_value) {
        return {};
    }
    b.CreateStore(new_value, place->addr);
    return WriteResult{.place = place.value(), .value = compound.yield_old ? old_value : new_value};
}

llvm::Constant* lower_constant(CodeGen& cg, ExecId eid);

llvm::GlobalVariable* const_global_for(CodeGen& cg, ExecId value_eid, llvm::StringRef name) {
    ConstGlobalMap& globals = cg.get_const_globals();
    if (const auto it = globals.find(value_eid.raw()); it != globals.end()) {
        return it->second;
    }
    llvm::Constant* constant = lower_constant(cg, value_eid);
    if (!constant) {
        return nullptr;
    }
    auto* global = new llvm::GlobalVariable(cg.get_llvm_mod(), constant->getType(), true,
                                            llvm::GlobalValue::PrivateLinkage, constant,
                                            name.empty() ? name : "." + name);
    if (llvm::Type* ty = mem_type_of(cg, value_eid)) {
        global->setAlignment(storage_align(cg, ty));
    }
    if (name.empty()) {
        global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    }
    globals[value_eid.raw()] = global;
    return global;
}

OptId<ExecId> compt_value_of(CodeGen& cg, const ExecVariable& var) {
    const Def& def = cg.get_hir_context().def(var.def_id);
    if (!def.compt || !def.holds<DefVariable>()) {
        return {};
    }
    return def.as<DefVariable>().compt_value.as_opt();
}

std::optional<Place> lower_deref_place(CodeGen& cg, ExecId eid, const ExecDeref& deref) {
    Context& ctx = cg.get_hir_context();
    const auto maybe_ptr_tid = ctx.infer_type_from_exec(deref.dereferenced);
    const Type* ptr_ty = maybe_ptr_tid.has_value()
                             ? &ctx.type(strip_deftypes(cg, maybe_ptr_tid.as_id()))
                             : nullptr;
    llvm::Type* pointee_ty = ptr_ty && (ptr_ty->holds<TypePtr>() || ptr_ty->holds<TypeRef>())
                                 ? lower_type(cg, ptr_ty->try_inner().as_id())
                                 : nullptr;
    if (!pointee_ty || pointee_ty->isVoidTy()) {
        cg.report_unsupported(eid, "dereferences of this type");
        return {};
    }
    llvm::Value* addr = lower_operand(cg, deref.dereferenced);
    if (!addr) {
        return {};
    }
    if (ctx.is_debug_build() && ptr_ty->holds<TypePtr>()) {
        emit_null_check(cg, eid, addr);
    }
    return Place{.addr = addr, .type = pointee_ty};
}

llvm::GlobalVariable* global_for(CodeGen& cg, DefId did);

llvm::Constant* lower_fn_ptr(CodeGen& cg, ExecId eid, const ExecFnPtr& fn_ptr);

bool has_static_storage(CodeGen& cg, DefId did) {
    Context& ctx = cg.get_hir_context();
    const Def& def = ctx.def(did);
    if (!def.holds<DefVariable>() || def.compt || def.generic) {
        return false;
    }
    if (def.statik) {
        return true;
    }
    return def.top_level && (def.parent.empty() || ctx.def(def.parent.as_id()).holds<DefModule>());
}

std::optional<Place> lower_subscript_place(CodeGen& cg, ExecId eid, const ExecSubscript& sub) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    const auto maybe_base_tid = ctx.infer_type_from_exec(sub.base);
    if (maybe_base_tid.empty()) {
        cg.report_unsupported(eid, "subscripts of this type");
        return {};
    }
    const Type& base_ty = ctx.type(strip_deftypes(cg, maybe_base_tid.as_id()));
    const auto maybe_inner = base_ty.try_inner();
    llvm::Type* elem_ty
        = maybe_inner.has_value() ? lower_type(cg, maybe_inner.as_id()) : b.getInt8Ty();
    if (!elem_ty || elem_ty->isVoidTy()) {
        cg.report_unsupported(eid, "subscripts of this type");
        return {};
    }
    llvm::Value* ptr = lower_operand(cg, sub.base);
    if (!ptr) {
        return {};
    }
    llvm::Value* idx = lower_operand(cg, sub.index);
    if (!idx) {
        return {};
    }
    llvm::Value* len = nullptr;
    if (base_ty.holds<TypeArr>()) {
        len = llvm::ConstantInt::get(cg.usize_type(), base_ty.as<TypeArr>().canonical_size);
    } else if (!base_ty.holds<TypePtr>()) {
        len = b.CreateExtractValue(ptr, 1);
        ptr = b.CreateExtractValue(ptr, 0);
    }
    if (ctx.is_debug_build()) {
        if (len) {
            cg.emit_panic_if(b.CreateICmpUGE(idx, len), rt_panic::bounds, {len, idx},
                             ctx.exec(eid).span);
        } else {
            emit_null_check(cg, eid, ptr);
        }
    }
    return Place{.addr = b.CreateInBoundsGEP(elem_ty, ptr, idx), .type = elem_ty};
}

std::optional<Place> lower_member_place(CodeGen& cg, const ExecMemberAccess& access) {
    Context& ctx = cg.get_hir_context();
    const auto owner_addr = [&]() -> llvm::Value* { return aggregate_addr(cg, access.owner); };
    const auto maybe_owner_tid = ctx.infer_type_from_exec(access.owner);
    if (maybe_owner_tid.has_value()
        && ctx.type(strip_deftypes(cg, maybe_owner_tid.as_id())).holds<TypeVariant>()) {
        const auto variant = variant_of(cg, access.owner);
        const auto offset
            = variant ? variant_member_offset(cg, variant->did, access.member) : std::nullopt;
        llvm::Type* member_ty
            = offset ? lower_type(cg, ctx.def(access.member).as<DefVariable>().type_id) : nullptr;
        llvm::Value* owner = member_ty ? owner_addr() : nullptr;
        if (!owner) {
            return {};
        }
        return Place{.addr = byte_offset(cg, owner, offset.value()), .type = member_ty};
    }
    if (maybe_owner_tid.has_value() && ctx.type(maybe_owner_tid.as_id()).holds<TypeUnion>()) {
        llvm::Type* member_ty = lower_type(cg, ctx.def(access.member).as<DefVariable>().type_id);
        llvm::Value* owner = member_ty ? owner_addr() : nullptr;
        return owner ? std::optional{Place{.addr = owner, .type = member_ty}} : std::nullopt;
    }
    const auto lowered = struct_of(cg, access.owner);
    if (!lowered.has_value()) {
        return {};
    }
    const auto field = lowered->fields[ctx.def(access.member).member_idx];
    llvm::Value* owner = owner_addr();
    if (!owner) {
        return {};
    }
    if (!field) {
        return Place{.addr = owner,
                     .type = lower_type(cg, ctx.def(access.member).as<DefVariable>().type_id)};
    }
    return Place{.addr = cg.get_builder().CreateStructGEP(lowered->type, owner, *field),
                 .type = lowered->type->getElementType(*field)};
}

std::optional<Place> lower_place(CodeGen& cg, ExecId eid) {
    const auto vs = Ovld{
        [&](const ExecVariable& t) -> std::optional<Place> {
            if (const auto compt_value = compt_value_of(cg, t); compt_value.has_value()) {
                llvm::GlobalVariable* global
                    = const_global_for(cg, compt_value.as_id(),
                                       cg.symbol_ref(cg.get_hir_context().def(t.def_id).name));
                if (!global) {
                    return {};
                }
                return Place{.addr = global, .type = lower_type(cg, t.type_id)};
            }
            const LocalSlotMap& slots = cg.get_fn_state().local_slots;
            const auto it = slots.find(t.def_id.raw());
            if (it == slots.end()) {
                if (!has_static_storage(cg, t.def_id)) {
                    cg.report_unsupported(eid, "variables with this storage");
                    return {};
                }
                llvm::GlobalVariable* global = global_for(cg, t.def_id);
                if (!global) {
                    return {};
                }
                return Place{.addr = global, .type = lower_type(cg, t.type_id)};
            }
            return it->second;
        },
        [&](const ExecMove& t) -> std::optional<Place> {
            const auto place = lower_place(cg, t.exec);
            store_drop_flag(cg, t.drop_flag, false);
            return place;
        },
        [&](const ExecDeref& t) -> std::optional<Place> { return lower_deref_place(cg, eid, t); },
        [&](const ExecMemberAccess& t) -> std::optional<Place> {
            return lower_member_place(cg, t);
        },
        [&](const ExecSubscript& t) -> std::optional<Place> {
            return lower_subscript_place(cg, eid, t);
        },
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
    if (!from.has_value() && to.has_value() && value->getType()->isPointerTy()) {
        return b.CreatePtrToInt(value, lower_builtin_type(cg, to.value()));
    }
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
        } else if (is_mem_type(result_ty)) {
            result_ty = b.getPtrTy();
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

llvm::Value* lower_c_return_value(CodeGen& cg, llvm::Value* value, const CAbiValue& c_ret) {
    if (c_ret.how != CAbiValue::pass::direct) {
        return nullptr;
    }
    if (c_ret.coerced == c_ret.type) {
        return value;
    }
    auto& b = cg.get_builder();
    llvm::Value* addr = is_mem_type(c_ret.type) ? value : materialize(cg, value, c_ret.type);
    llvm::SmallVector<llvm::Value*, 2> parts{};
    load_c_parts(cg, c_ret, addr, parts);
    if (!c_ret.coerced->isStructTy()) {
        return parts.front();
    }
    llvm::Value* result = llvm::PoisonValue::get(c_ret.coerced);
    for (auto i = 0u; i < parts.size(); ++i) {
        result = b.CreateInsertValue(result, parts[i], i);
    }
    return result;
}

llvm::Value* lower_return(CodeGen& cg, const ExecReturn& ret) {
    auto& b = cg.get_builder();
    llvm::Value* value = nullptr;
    if (ret.return_value.has_value()) {
        value = lower_operand(cg, ret.return_value.as_id());
        if (cg.failed()) {
            return nullptr;
        }
    }
    if (value && cg.get_fn_state().sret) {
        store_value(cg, value,
                    Place{.addr = cg.get_fn_state().sret,
                          .type = mem_type_of(cg, ret.return_value.as_id())});
        value = nullptr;
    }
    if (const auto& c_ret = cg.get_fn_state().c_ret; value && c_ret.has_value()) {
        value = lower_c_return_value(cg, value, c_ret.value());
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

llvm::Value* lower_panic(CodeGen& cg, ExecId eid, const ExecPanic& panic) {
    auto& b = cg.get_builder();
    const Context& ctx = cg.get_hir_context();
    llvm::Value* len = nullptr;
    llvm::Value* ptr = nullptr;
    if (panic.message.has_value()) {
        llvm::Value* msg = lower_value(cg, panic.message.as_id());
        if (cg.failed()) {
            return nullptr;
        }
        ptr = b.CreateExtractValue(msg, 0);
        llvm::Value* raw_len = b.CreateExtractValue(msg, 1);
        len = b.CreateTrunc(
            b.CreateBinaryIntrinsic(llvm::Intrinsic::umin, raw_len,
                                    llvm::ConstantInt::get(raw_len->getType(), INT32_MAX)),
            b.getInt32Ty());
    } else {
        const std::string_view default_msg = panic.todo ? "unresolved todo" : "explicit panic";
        len = b.getInt32(default_msg.size());
        ptr = cg.str_global_for(cg.get_hir_context().symbol_id(default_msg));
    }
    cg.emit_panic(panic.todo && panic.message.has_value() ? rt_panic::todo : rt_panic::msg,
                  {len, ptr}, ctx.exec(eid).span);
    continue_in_dead_block(cg);
    if (panic.result_tid.empty()) {
        return nullptr;
    }
    llvm::Type* ty = lower_type(cg, panic.result_tid.as_id());
    if (!ty || ty->isVoidTy()) {
        return nullptr;
    }
    return llvm::PoisonValue::get(is_mem_type(ty) ? b.getPtrTy() : ty);
}

llvm::Value* load_place(CodeGen& cg, ExecId eid) {
    const auto place = lower_place(cg, eid);
    if (!place.has_value()) {
        return nullptr;
    }
    return is_mem_type(place->type) ? place->addr
                                    : cg.get_builder().CreateLoad(place->type, place->addr);
}

llvm::Value* lower_variable(CodeGen& cg, ExecId eid, const ExecVariable& var) {
    if (const auto compt_value = compt_value_of(cg, var); compt_value.has_value()) {
        return lower_value(cg, compt_value.as_id());
    }
    return load_place(cg, eid);
}

llvm::Value* lower_address_of(CodeGen& cg, ExecId inner, bool mut) {
    if (cg.get_hir_context().is_lvalue(inner)) {
        const auto place = lower_place(cg, inner);
        return place.has_value() ? place->addr : nullptr;
    }
    if (!mut && cg.get_hir_context().exec(inner).compt) {
        return const_global_for(cg, inner, {});
    }
    llvm::Value* value = lower_operand(cg, inner);
    if (!value) {
        return nullptr;
    }
    llvm::Type* mem_ty = mem_type_of(cg, inner);
    if (mem_ty && !cg.get_hir_context().exec(inner).compt) {
        return value;
    }
    return materialize(cg, value, mem_ty ? mem_ty : value->getType());
}

/// a bare top-level name gets a leading `..`, since C could have a symbol by the same name
std::string symbol_name(CodeGen& cg, DefId did) {
    Context& ctx = cg.get_hir_context();
    std::string name = fully_qualified_name(ctx, did);
    return name == ctx.symbol(ctx.def(did).name) ? ".." + name : name;
}

bool in_root_file(const Def& def) {
    return !def.span.is_generated() && def.span.file_id == Context::root_file();
}

bool is_closure_body(Context& ctx, const Def& def) {
    if (def.parent.empty()) {
        return false;
    }
    const Def& parent = ctx.def(def.parent.as_id());
    return parent.holds<DefStruct>() && parent.as<DefStruct>().closure_in.has_value();
}

/// other objects may define whatever was imported too, so those copies get merged
llvm::GlobalValue::LinkageTypes linkage_for(CodeGen& cg, DefId did) {
    Context& ctx = cg.get_hir_context();
    const Def& def = ctx.def(did);
    if (!cg.building_for_linking()) {
        return def.exported ? llvm::GlobalValue::ExternalLinkage
                            : llvm::GlobalValue::InternalLinkage;
    }
    if (!def.exported
        && (!def.pub || ctx.search_for_gen_args_for_def(did).has_value()
            || is_closure_body(ctx, def))) {
        return llvm::GlobalValue::InternalLinkage;
    }
    return in_root_file(def) ? llvm::GlobalValue::ExternalLinkage
                             : llvm::GlobalValue::WeakODRLinkage;
}

void set_linkage(CodeGen& cg, llvm::GlobalObject* object, llvm::GlobalValue::LinkageTypes linkage) {
    object->setLinkage(linkage);
    llvm::Module& mod = cg.get_llvm_mod();
    if (object->isWeakForLinker() && mod.getTargetTriple().supportsCOMDAT()) {
        object->setComdat(mod.getOrInsertComdat(object->getName()));
    }
}

bool crosses_in_memory(CodeGen& cg, const DefFunction& fn_def) {
    Context& ctx = cg.get_hir_context();
    return (fn_def.return_type.has_value()
            && is_mem_type(lower_type(cg, fn_def.return_type.as_id())))
           || llvm::any_of(fn_def.param_types, [&](const auto tidx) {
                  return is_mem_type(lower_type(cg, ctx.type_id(tidx)));
              });
}

llvm::Function* create_function(CodeGen& cg, DefId did, bool is_entry_main) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    const Def& def = ctx.def(did);
    const DefFunction& fn_def = def.as<DefFunction>();

    llvm::SmallVector<llvm::Type*, 8> param_tys;
    llvm::FunctionType* fn_ty
        = lower_fn_type(cg, fn_def.param_types, fn_def.return_type, param_tys,
                        is_entry_main ? b.getInt32Ty() : b.getVoidTy(), fn_def.variadic);
    if (!fn_ty) {
        if (param_tys.size() < fn_def.params.len()) {
            cg.report_unsupported_def(ctx.def_id(fn_def.params.get(param_tys.size())),
                                      "parameters of this type");
        } else {
            cg.report_unsupported_def(did, "this return type");
        }
        return nullptr;
    }
    std::optional<CSignature> c_sig{};
    if (is_c_function(cg, did) && !is_entry_main) {
        c_sig = c_signature_for(cg, did);
        if (c_sig.has_value()) {
            fn_ty = c_sig->fn_ty;
        } else if (crosses_in_memory(cg, fn_def)) {
            cg.report_unsupported_def(did, "C functions with these types");
            return nullptr;
        }
    }
    const bool args_main = is_entry_main && fn_def.params.len();
    const std::string name = args_main ? std::string{"bear.main"}
                             : def.abi == abi_lang::c && fn_def.body.empty()
                                 ? c_symbol_name(cg, cg.symbol_ref(def.name))
                             : (is_entry_main || def.abi == abi_lang::c)
                                 ? std::string{cg.symbol_ref(def.name)}
                                 : symbol_name(cg, did);
    llvm::Function* fn = cg.get_llvm_mod().getFunction(name);
    if (!fn || !fn_def.body.empty() || !fn->isDeclaration() || fn->getFunctionType() != fn_ty) {
        assert((!fn || fn->isDeclaration()) && "two definitions share a symbol name");
        fn = llvm::Function::Create(fn_ty, llvm::GlobalValue::ExternalLinkage, name,
                                    cg.get_llvm_mod());
        if (args_main) {
            fn->setLinkage(llvm::GlobalValue::InternalLinkage);
        } else if (!is_entry_main && fn_def.body.has_value()) {
            set_linkage(cg, fn, linkage_for(cg, did));
        }
    }
    if (fn_def.body.has_value()) {
        cg.queue_function(did);
        // like clang at -O0, keep every definition out of the optimizer
        if (cg.get_args().opt_level == 0) {
            fn->addFnAttr(llvm::Attribute::NoInline);
            fn->addFnAttr(llvm::Attribute::OptimizeNone);
        }
    }
    if (c_sig.has_value()) {
        fn->setAttributes(c_sig->attrs.addFnAttributes(
            cg.get_llvm_context(),
            llvm::AttrBuilder{cg.get_llvm_context(), fn->getAttributes().getFnAttrs()}));
        cg.get_functions()[did.raw()] = fn;
        return fn;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const unsigned sret = fn_ty->getNumParams() - fn_def.params.len();
    if (sret) {
        fn->addParamAttr(0, llvm::Attribute::getWithStructRetType(
                                cg.get_llvm_context(), lower_type(cg, fn_def.return_type.as_id())));
        fn->addParamAttr(0, llvm::Attribute::NoAlias);
    }
    for (auto i = 0u; i < fn_def.param_types.len(); ++i) {
        if (llvm::Type* ty = lower_type(cg, ctx.type_id(fn_def.param_types.get(i)));
            is_mem_type(ty)) {
            fn->addParamAttr(i + sret, llvm::Attribute::NoAlias);
            fn->addDereferenceableParamAttr(i + sret, dl.getTypeAllocSize(ty));
        }
    }
    cg.get_functions()[did.raw()] = fn;
    return fn;
}

bool is_runtime_function(CodeGen& cg, DefId did) {
    Context& ctx = cg.get_hir_context();
    const Def& def = ctx.def(did);
    if (!def.holds<DefFunction>() || def.compt || def.generic) {
        return false;
    }
    for (const auto pidx : def.as<DefFunction>().params) {
        if (ctx.def(pidx).compt) {
            return false;
        }
    }
    return true;
}

llvm::Function* function_for(CodeGen& cg, DefId did) {
    if (const auto it = cg.get_functions().find(did.raw()); it != cg.get_functions().end()) {
        return it->second;
    }
    if (!is_runtime_function(cg, did)) {
        return nullptr;
    }
    return create_function(cg, did, false);
}

llvm::Constant* fit_struct_constant(CodeGen& cg, llvm::StructType* ty,
                                    llvm::ArrayRef<llvm::Constant*> elems) {
    bool exact = true;
    for (unsigned i = 0; i < elems.size(); ++i) {
        exact &= elems[i]->getType() == ty->getElementType(i);
    }
    if (exact) {
        return llvm::ConstantStruct::get(ty, elems);
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::StructLayout* layout = dl.getStructLayout(ty);
    llvm::Type* byte = llvm::Type::getInt8Ty(cg.get_llvm_context());
    llvm::SmallVector<llvm::Constant*, 16> packed;
    uint64_t end = 0;
    const auto pad_to = [&](uint64_t offset) {
        if (offset > end) {
            packed.push_back(
                llvm::Constant::getNullValue(llvm::ArrayType::get(byte, offset - end)));
        }
        end = offset;
    };
    for (unsigned i = 0; i < elems.size(); ++i) {
        pad_to(layout->getElementOffset(i));
        packed.push_back(elems[i]);
        end += dl.getTypeAllocSize(elems[i]->getType());
    }
    pad_to(layout->getSizeInBytes());
    return llvm::ConstantStruct::getAnon(cg.get_llvm_context(), packed, true);
}

llvm::Constant* lower_constant(CodeGen& cg, ExecId eid) {
    Context& ctx = cg.get_hir_context();
    const Exec& exec = ctx.exec(eid);
    if (exec.is_list()) {
        llvm::ArrayType* ty = array_type_of(cg, eid);
        if (!ty) {
            cg.report_unsupported(eid, "list literals of this type");
            return nullptr;
        }
        llvm::SmallVector<llvm::Constant*, 16> elems;
        bool exact = true;
        const bool repeats = exec.holds<ExecArrayInit>();
        for (size_t i = 0; i < (repeats ? 1 : exec.list_len()); ++i) {
            llvm::Constant* elem = lower_constant(cg, exec.list_elem(ctx, i));
            if (!elem) {
                return nullptr;
            }
            exact &= elem->getType() == ty->getElementType();
            elems.push_back(elem);
        }
        if (repeats) {
            if (elems.front()->isNullValue()) {
                return llvm::Constant::getNullValue(ty);
            }
            llvm::Constant* elem = elems.front(); // not by ref, since assign reallocates
            elems.assign(exec.list_len(), elem);
        }
        return exact ? llvm::ConstantArray::get(ty, elems)
                     : llvm::ConstantStruct::getAnon(cg.get_llvm_context(), elems, true);
    }
    if (exec.holds<ExecUnionInit>()) {
        const ExecUnionInit init = exec.as<ExecUnionInit>();
        auto* union_ty = llvm::dyn_cast_or_null<llvm::StructType>(mem_type_of(cg, eid));
        llvm::Constant* member = union_ty ? lower_constant(cg, init.member_init) : nullptr;
        if (!member) {
            return nullptr;
        }
        const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
        const uint64_t pad = dl.getTypeAllocSize(union_ty) - dl.getTypeAllocSize(member->getType());
        llvm::SmallVector<llvm::Constant*, 2> elems{member};
        if (pad) {
            elems.push_back(llvm::Constant::getNullValue(
                llvm::ArrayType::get(llvm::Type::getInt8Ty(cg.get_llvm_context()), pad)));
        }
        return member->getType() == union_ty->getElementType(0)
                   ? llvm::ConstantStruct::get(union_ty, elems)
                   : llvm::ConstantStruct::getAnon(cg.get_llvm_context(), elems);
    }
    if (exec.holds<ExecVariantInit>()) {
        const ExecVariantInit init = exec.as<ExecVariantInit>();
        const auto variant = variant_of(cg, eid);
        const Exec& payload = ctx.exec(init.payload_init);
        if (!variant || !payload.holds<ExecVariantFieldInit>()) {
            return nullptr;
        }
        const ExecVariantFieldInit field_init = payload.as<ExecVariantFieldInit>();
        const auto offsets = variant_field_offsets(cg, field_init.variant_field_def_id);
        const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
        llvm::SmallVector<llvm::Constant*, 8> packed;
        uint64_t end = 0;
        const auto place_at = [&](uint64_t offset, llvm::Constant* c) {
            if (offset > end) {
                packed.push_back(llvm::Constant::getNullValue(llvm::ArrayType::get(
                    llvm::Type::getInt8Ty(cg.get_llvm_context()), offset - end)));
            }
            packed.push_back(c);
            end = offset + dl.getTypeAllocSize(c->getType());
        };
        for (HirSize i = 0; i < field_init.member_inits.len(); ++i) {
            llvm::Constant* member
                = lower_constant(cg, ctx.exec_id(field_init.member_inits.get(i)));
            if (!member) {
                return nullptr;
            }
            place_at(offsets[i], member);
        }
        place_at(variant->discrim_offset,
                 llvm::ConstantInt::get(variant->discrim_ty, init.active_member_idx));
        const uint64_t size = dl.getTypeAllocSize(variant->type);
        if (size > end) {
            packed.push_back(llvm::Constant::getNullValue(
                llvm::ArrayType::get(llvm::Type::getInt8Ty(cg.get_llvm_context()), size - end)));
        }
        return llvm::ConstantStruct::getAnon(cg.get_llvm_context(), packed, true);
    }
    if (exec.holds<ExecComptConstant>()) {
        return lower_compt_constant(cg, exec.as<ExecComptConstant>());
    }
    if (exec.holds<ExecStructInit>()) {
        const auto lowered = struct_of(cg, eid);
        if (!lowered.has_value()) {
            return nullptr;
        }
        llvm::SmallVector<llvm::Constant*, 8> elems;
        for (llvm::Type* elem_ty : lowered->type->elements()) {
            elems.push_back(llvm::Constant::getNullValue(elem_ty));
        }
        const auto inits = exec.as<ExecStructInit>().member_inits;
        for (HirSize i = 0; i < inits.len(); ++i) {
            llvm::Constant* elem = lower_constant(cg, ctx.exec_id(inits.get(i)));
            if (!elem) {
                return nullptr;
            }
            if (const auto field = lowered->fields[i]) {
                elems[*field] = elem;
            }
        }
        return fit_struct_constant(cg, lowered->type, elems);
    }
    if (exec.holds<ExecFnPtr>()) {
        return lower_fn_ptr(cg, eid, exec.as<ExecFnPtr>());
    }
    cg.report_unsupported(eid, "constants of this kind");
    return nullptr;
}

std::string static_global_name(CodeGen& cg, DefId did, llvm::StringRef suffix) {
    Context& ctx = cg.get_hir_context();
    const Def& def = ctx.def(did);
    if (def.top_level || !cg.get_fn_state().fn) {
        return symbol_name(cg, did) + suffix.str();
    }
    const std::string base
        = (cg.get_fn_state().fn->getName() + "." + cg.symbol_ref(def.name) + suffix).str();
    // same-named statics in one function are numbered in order, so every object agrees
    std::string name = base;
    for (unsigned i = 1; cg.get_llvm_mod().getNamedValue(name); ++i) {
        name = base + "#" + std::to_string(i);
    }
    return name;
}

bool has_mut_storage(CodeGen& cg, TypeId tid) {
    const Context& ctx = cg.get_hir_context();
    while (!ctx.type(tid).mut) {
        const Type& ty = ctx.type(strip_deftypes(cg, tid));
        if (ty.mut || !ty.holds<TypeArr>()) {
            return ty.mut;
        }
        tid = ty.as<TypeArr>().inner;
    }
    return true;
}

llvm::GlobalVariable* global_for(CodeGen& cg, DefId did) {
    StaticGlobalMap& globals = cg.get_static_globals();
    if (const auto it = globals.find(did.raw()); it != globals.end()) {
        return it->second;
    }
    Context& ctx = cg.get_hir_context();
    const Def& def = ctx.def(did);
    const DefVariable& var = def.as<DefVariable>();

    llvm::Type* ty = lower_type(cg, var.type_id);
    if (!ty || ty->isVoidTy()) {
        cg.report_unsupported_def(did, "statics of this type");
        return nullptr;
    }

    if (def.abi == abi_lang::c) {
        auto* global = new llvm::GlobalVariable(cg.get_llvm_mod(), ty, false,
                                                llvm::GlobalValue::ExternalLinkage, nullptr,
                                                cg.symbol_ref(def.name));
        global->setAlignment(cg.get_llvm_mod().getDataLayout().getABITypeAlign(ty));
        globals[did.raw()] = global;
        return global;
    }
    if (!var.compt_value.has_value()) {
        cg.report_unsupported_def(did, "statics without a constant initializer");
        return nullptr;
    }
    llvm::Constant* init
        = ctx.type(var.type_id).holds<TypeRef>()
                  && !ctx.type(ctx.infer_type_from_exec(var.compt_value.as_id()).as_id())
                          .holds<TypeRef>()
              ? const_global_for(cg, var.compt_value.as_id(), {})
              : lower_constant(cg, var.compt_value.as_id());
    if (!init) {
        return nullptr;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    if (init->getType() != ty
        && (!is_mem_type(ty) || dl.getTypeAllocSize(init->getType()) != dl.getTypeAllocSize(ty))) {
        cg.report_unsupported_def(did, "static initializers of this type");
        return nullptr;
    }

    const bool mut = has_mut_storage(cg, var.type_id);
    llvm::GlobalValue::LinkageTypes linkage
        = def.top_level ? linkage_for(cg, did) : llvm::GlobalValue::InternalLinkage;
    std::string file_suffix{};
    // merged functions must share their mutable state, even if it's private to its file
    const bool shared_private = mut && linkage == llvm::GlobalValue::InternalLinkage
                                && cg.building_for_linking() && !in_root_file(def);
    if (shared_private) {
        linkage = llvm::GlobalValue::WeakODRLinkage;
        if (!def.span.is_generated()) {
            file_suffix = " in " + std::string{ctx.file_name(def.span.file_id)};
        }
    }
    auto* global = new llvm::GlobalVariable(cg.get_llvm_mod(), init->getType(), !mut,
                                            llvm::GlobalValue::ExternalLinkage, init,
                                            static_global_name(cg, did, file_suffix));
    set_linkage(cg, global, linkage);
    if (shared_private) {
        global->setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
    global->setAlignment(std::max(storage_align(cg, ty),
                                  llvm::Align{std::max<uint64_t>(def.alignment_preference, 1)}));
    globals[did.raw()] = global;
    declare_global_debug_info(cg, did, global);
    return global;
}

llvm::Constant* lower_fn_ptr(CodeGen& cg, ExecId eid, const ExecFnPtr& fn_ptr) {
    llvm::Function* fn = function_for(cg, fn_ptr.func_def_id);
    if (fn && is_c_function(cg, fn_ptr.func_def_id)) {
        if (const auto c_sig = c_signature_for(cg, fn_ptr.func_def_id);
            c_sig.has_value() && c_sig->has_aggregate) {
            cg.report_unsupported(eid, "pointers to C functions that take or return structs");
            return nullptr;
        }
    }
    if (!fn && !cg.failed()) {
        cg.report_unsupported(eid, "references to this function");
    }
    if (fn && fn->isVarArg()) {
        cg.report_unsupported(eid, "pointers to variadic functions");
        return nullptr;
    }
    return fn;
}

bool is_fresh_memory(CodeGen& cg, ExecId eid) {
    const Exec& exec = cg.get_hir_context().exec(eid);
    return exec.holds<ExecFnCall>()
           || (exec.holds_any_of<ExecListLiteral, ExecArrayInit, ExecStructInit, ExecUnionInit>()
               && !exec.compt);
}

struct CCallResult {
    llvm::Value* result; // may be null
};

/// - returns none if the target's C ABI isn't supported
std::optional<CCallResult> lower_c_call(CodeGen& cg, ExecId eid, const ExecFnCall& call,
                                        DefId func_did, llvm::Function* fn) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    const HirSize param_cnt = ctx.def(func_did).as<DefFunction>().params.len();

    llvm::SmallVector<TypeId, 4> variadic_tids{};
    for (HirSize i = param_cnt; i < call.args.len(); ++i) {
        const ExecId arg_eid = ctx.exec_id(call.args.get(i));
        const auto maybe_tid = ctx.infer_type_from_exec(arg_eid);
        if (maybe_tid.empty()) {
            cg.report_unsupported(arg_eid, "arguments of this type");
            return CCallResult{nullptr};
        }
        variadic_tids.push_back(maybe_tid.as_id());
    }
    const auto sig = c_signature_for(cg, func_did, variadic_tids);
    if (!sig.has_value()) {
        if (!variadic_tids.empty() && c_signature_for(cg, func_did).has_value()) {
            cg.report_unsupported(eid, "variadic arguments of these types");
            return CCallResult{nullptr};
        }
        return std::nullopt;
    }
    if (sig->params.size() != call.args.len()) {
        cg.report_unsupported(eid, "calls with this many arguments");
        return CCallResult{nullptr};
    }

    llvm::SmallVector<llvm::Value*, 8> args{};
    if (sig->ret.how == CAbiValue::pass::indirect) {
        args.push_back(materialize(cg, nullptr, sig->ret.type));
    }
    for (HirSize i = 0; i < call.args.len(); ++i) {
        const ExecId arg_eid = ctx.exec_id(call.args.get(i));
        const CAbiValue& param = sig->params[i];
        llvm::Value* arg = lower_operand(cg, arg_eid);
        if (!arg) {
            return CCallResult{nullptr};
        }
        const bool in_mem = is_mem_type(param.type);
        if (in_mem ? mem_type_of(cg, arg_eid) != param.type : arg->getType() != param.type) {
            cg.report_unsupported(arg_eid, "arguments of this type");
            return CCallResult{nullptr};
        }
        switch (param.how) {
        case CAbiValue::pass::ignore:
            break;
        case CAbiValue::pass::indirect:
            args.push_back(
                in_mem && is_fresh_memory(cg, arg_eid) ? arg : materialize(cg, arg, param.type));
            break;
        case CAbiValue::pass::direct:
            if (param.coerced == param.type && !param.type->isAggregateType()) {
                args.push_back(arg);
            } else {
                load_c_parts(cg, param, in_mem ? arg : materialize(cg, arg, param.type), args);
            }
            break;
        }
    }

    llvm::CallInst* result = b.CreateCall(sig->fn_ty, fn, args);
    result->setAttributes(sig->attrs);
    const CAbiValue& ret = sig->ret;
    if (!ret.type) {
        return CCallResult{nullptr};
    }
    if (ret.how == CAbiValue::pass::direct && ret.coerced == ret.type) {
        return CCallResult{result};
    }
    llvm::Value* slot = ret.how == CAbiValue::pass::indirect
                            ? args.front()
                            : static_cast<llvm::Value*>(materialize(cg, nullptr, ret.type));
    if (ret.how == CAbiValue::pass::direct) {
        llvm::SmallVector<llvm::Value*, 2> parts{};
        if (auto* struct_ty = llvm::dyn_cast<llvm::StructType>(ret.coerced)) {
            for (auto i = 0u; i < struct_ty->getNumElements(); ++i) {
                parts.push_back(b.CreateExtractValue(result, i));
            }
        } else {
            parts.push_back(result);
        }
        store_c_parts(cg, ret, parts, slot);
    }
    return CCallResult{is_mem_type(ret.type) ? slot : b.CreateLoad(ret.type, slot)};
}

llvm::Value* lower_call(CodeGen& cg, ExecId eid, const ExecFnCall& call) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();

    llvm::FunctionType* fn_ty = nullptr;
    llvm::Value* callee = nullptr;
    llvm::SmallVector<llvm::Type*, 8> param_tys;
    if (const Exec& callee_exec = ctx.exec(call.callee); callee_exec.holds<ExecFnPtr>()) {
        llvm::Function* fn = function_for(cg, callee_exec.as<ExecFnPtr>().func_def_id);
        if (!fn) {
            if (!cg.failed()) {
                cg.report_unsupported(eid, "calls to this function");
            }
            return nullptr;
        }
        fn_ty = fn->getFunctionType();
        callee = fn;
        if (is_c_function(cg, callee_exec.as<ExecFnPtr>().func_def_id)) {
            if (const auto handled
                = lower_c_call(cg, eid, call, callee_exec.as<ExecFnPtr>().func_def_id, fn)) {
                return handled->result;
            }
        }
    } else if (const auto maybe_tid = ctx.infer_type_from_exec(call.callee);
               maybe_tid.has_value()) {
        if (const Type& ty = ctx.type(strip_deftypes(cg, maybe_tid.as_id()));
            ty.holds<TypeFnPtr>()) {
            fn_ty = lower_fn_type(cg, ty.as<TypeFnPtr>().param_types,
                                  ty.as<TypeFnPtr>().return_type, param_tys, b.getVoidTy());
        }
    }
    if (!fn_ty) {
        cg.report_unsupported(eid, "calls through this function type");
        return nullptr;
    }

    if (!callee) {
        callee = lower_operand(cg, call.callee);
        if (!callee) {
            return nullptr;
        }
    }
    llvm::SmallVector<llvm::Value*, 8> args;
    llvm::Type* sret_ty = fn_ty->getReturnType()->isVoidTy() ? mem_type_of(cg, eid) : nullptr;
    if (sret_ty) {
        args.push_back(materialize(cg, nullptr, sret_ty));
    }
    for (const auto aidx : call.args) {
        const ExecId arg_eid = ctx.exec_id(aidx);
        llvm::Value* arg = lower_operand(cg, arg_eid);
        if (!arg) {
            return nullptr;
        }
        const bool fixed = args.size() < fn_ty->getNumParams();
        llvm::Type* mem_ty = mem_type_of(cg, arg_eid);
        if ((fixed && arg->getType() != fn_ty->getParamType(args.size()))
            || (!fixed && (!fn_ty->isVarArg() || arg->getType()->isAggregateType() || mem_ty))) {
            cg.report_unsupported(arg_eid, "arguments of this type");
            return nullptr;
        }
        args.push_back(mem_ty && !is_fresh_memory(cg, arg_eid) ? materialize(cg, arg, mem_ty)
                                                               : arg);
    }
    if (args.size() < fn_ty->getNumParams()) {
        cg.report_unsupported(eid, "calls with this many arguments");
        return nullptr;
    }
    llvm::CallInst* result = b.CreateCall(fn_ty, callee, args);
    if (sret_ty) {
        // indirect calls see no callee attrs, and some ABIs pass sret elsewhere (aarch64: x8)
        result->addParamAttr(0,
                             llvm::Attribute::getWithStructRetType(cg.get_llvm_context(), sret_ty));
        return args.front();
    }
    return fn_ty->getReturnType()->isVoidTy() ? nullptr : result;
}

llvm::Value* lower_builtin_access(CodeGen& cg, const ExecBuiltinAccess& access) {
    if (access.kind == builtin_access::variant_discriminant) {
        const auto variant = variant_of(cg, access.from);
        llvm::Value* addr = variant ? aggregate_addr(cg, access.from) : nullptr;
        if (!addr) {
            return nullptr;
        }
        return load_discriminant(cg, variant.value(), addr);
    }
    llvm::Value* from = lower_operand(cg, access.from);
    if (!from) {
        return nullptr;
    }
    const bool second = access.kind == builtin_access::str_len
                        || access.kind == builtin_access::slice_len
                        || access.kind == builtin_access::range_end;
    return cg.get_builder().CreateExtractValue(from, second ? 1 : 0);
}

llvm::Value* lower_list_literal(CodeGen& cg, ExecId eid, const ExecListLiteral& list) {
    Context& ctx = cg.get_hir_context();
    if (ctx.exec(eid).compt) {
        return const_global_for(cg, eid, {});
    }
    llvm::ArrayType* ty = array_type_of(cg, eid);
    if (!ty) {
        cg.report_unsupported(eid, "list literals of this type");
        return nullptr;
    }
    llvm::AllocaInst* slot = materialize(cg, nullptr, ty);
    uint64_t i = 0;
    for (const auto eidx : list.elems) {
        llvm::Value* elem = lower_operand(cg, ctx.exec_id(eidx));
        if (!elem) {
            return nullptr;
        }
        store_value(cg, elem,
                    Place{.addr = cg.get_builder().CreateConstInBoundsGEP2_64(ty, slot, 0, i++),
                          .type = ty->getElementType()});
    }
    return slot;
}

llvm::Value* lower_array_init(CodeGen& cg, ExecId eid, const ExecArrayInit& init) {
    if (cg.get_hir_context().exec(eid).compt) {
        return const_global_for(cg, eid, {});
    }
    llvm::ArrayType* ty = array_type_of(cg, eid);
    if (!ty) {
        cg.report_unsupported(eid, "array inits of this type");
        return nullptr;
    }
    llvm::AllocaInst* slot = materialize(cg, nullptr, ty);
    llvm::Value* elem = lower_operand(cg, init.elem);
    if (!elem) {
        return nullptr;
    }
    auto& b = cg.get_builder();
    llvm::Type* usize = cg.usize_type();
    llvm::Type* elem_ty = ty->getElementType();
    llvm::BasicBlock* pred_bb = b.GetInsertBlock();
    llvm::BasicBlock* fill_bb = detached_block(cg, "fill");
    llvm::BasicBlock* filled_bb = detached_block(cg, "filled");
    b.CreateBr(fill_bb);

    enter_block(cg, fill_bb);
    llvm::PHINode* i = b.CreatePHI(usize, 2);
    i->addIncoming(llvm::ConstantInt::get(usize, 0), pred_bb);
    store_value(cg, elem, Place{.addr = b.CreateInBoundsGEP(elem_ty, slot, i), .type = elem_ty});
    llvm::Value* next = b.CreateNUWAdd(i, llvm::ConstantInt::get(usize, 1));
    i->addIncoming(next, fill_bb);
    b.CreateCondBr(b.CreateICmpULT(next, llvm::ConstantInt::get(usize, init.len)), fill_bb,
                   filled_bb);

    enter_block(cg, filled_bb);
    return slot;
}

llvm::Value* lower_struct_init(CodeGen& cg, ExecId eid, const ExecStructInit& init) {
    Context& ctx = cg.get_hir_context();
    if (ctx.exec(eid).compt) {
        return const_global_for(cg, eid, {});
    }
    const auto lowered = struct_of(cg, eid);
    if (!lowered.has_value()) {
        return nullptr;
    }
    llvm::AllocaInst* slot = materialize(cg, nullptr, lowered->type);
    for (HirSize n = 0; n < init.member_inits.len(); ++n) {
        const HirSize i
            = init.written_order.is_empty() ? n : ctx.def(init.written_order.get(n)).member_idx;
        llvm::Value* member = lower_operand(cg, ctx.exec_id(init.member_inits.get(i)));
        if (!member) {
            return nullptr;
        }
        if (const auto field = lowered->fields[i]) {
            store_value(cg, member,
                        Place{.addr = cg.get_builder().CreateStructGEP(lowered->type, slot, *field),
                              .type = lowered->type->getElementType(*field)});
        }
    }
    return slot;
}

llvm::Value* lower_union_init(CodeGen& cg, ExecId eid, const ExecUnionInit& init) {
    Context& ctx = cg.get_hir_context();
    if (ctx.exec(eid).compt) {
        return const_global_for(cg, eid, {});
    }
    llvm::Type* union_ty = mem_type_of(cg, eid);
    const DefId member_did
        = ctx.def_id(ctx.ordered_defs_for(init.union_def_id).get(init.active_member_idx));
    llvm::Type* member_ty
        = union_ty ? lower_type(cg, ctx.def(member_did).as<DefVariable>().type_id) : nullptr;
    if (!member_ty) {
        cg.report_unsupported(eid, "union inits of this type");
        return nullptr;
    }
    llvm::Value* member = lower_operand(cg, init.member_init);
    if (!member) {
        return nullptr;
    }
    llvm::AllocaInst* slot = materialize(cg, nullptr, union_ty);
    store_value(cg, member, Place{.addr = slot, .type = member_ty});
    return slot;
}

llvm::Value* lower_variant_init(CodeGen& cg, ExecId eid, const ExecVariantInit& init) {
    Context& ctx = cg.get_hir_context();
    if (ctx.exec(eid).compt) {
        return const_global_for(cg, eid, {});
    }
    const auto variant = variant_of(cg, eid);
    if (!variant) {
        return nullptr;
    }
    const Exec& payload = ctx.exec(init.payload_init);
    if (!payload.holds<ExecVariantFieldInit>()) {
        cg.report_unsupported(eid, "variant inits of this kind");
        return nullptr;
    }
    const ExecVariantFieldInit field_init = payload.as<ExecVariantFieldInit>();
    const auto members = ctx.def(field_init.variant_field_def_id).as<DefVariantField>().members;
    const auto offsets = variant_field_offsets(cg, field_init.variant_field_def_id);
    llvm::AllocaInst* slot = materialize(cg, nullptr, variant->type);
    for (HirSize i = 0; i < field_init.member_inits.len(); ++i) {
        llvm::Type* member_ty = lower_type(cg, ctx.def(members.get(i)).as<DefVariable>().type_id);
        llvm::Value* member = lower_operand(cg, ctx.exec_id(field_init.member_inits.get(i)));
        if (!member) {
            return nullptr;
        }
        store_value(cg, member,
                    Place{.addr = byte_offset(cg, slot, offsets[i]), .type = member_ty});
    }
    cg.get_builder().CreateStore(
        llvm::ConstantInt::get(variant->discrim_ty, init.active_member_idx),
        byte_offset(cg, slot, variant->discrim_offset));
    return slot;
}

/// whether `subject` (the scrutinee's value, or a variant's discriminant) matches `pattern`
llvm::Value* lower_pattern_test(CodeGen& cg, llvm::Value* subject, std::optional<builtin_type> bt,
                                ExecId pattern) {
    auto& b = cg.get_builder();
    const Exec& exec = cg.get_hir_context().exec(pattern);
    const bool is_signed = bt.has_value() && builtin_is_signed_int(bt.value());
    const bool is_float = bt.has_value() && builtin_is_float(bt.value());
    if (exec.holds<ExecRange>()) {
        const ExecRange range = exec.as<ExecRange>();
        llvm::Value* start = lower_operand(cg, range.start);
        llvm::Value* end = start ? lower_operand(cg, range.end) : nullptr;
        if (!end) {
            return nullptr;
        }
        const auto above_start
            = cmp_predicate(binary_op::greater_than_or_equal, is_float, is_signed);
        const auto below_end
            = cmp_predicate(range.inclusive ? binary_op::less_than_or_equal : binary_op::less_than,
                            is_float, is_signed);
        return b.CreateAnd(b.CreateCmp(above_start, subject, start),
                           b.CreateCmp(below_end, subject, end));
    }
    llvm::Value* value = lower_operand(cg, pattern);
    if (!value) {
        return nullptr;
    }
    if (bt == builtin_type::str) {
        return lower_str_eq(cg, false, subject, value);
    }
    return b.CreateCmp(cmp_predicate(binary_op::bool_equal, is_float, is_signed), subject, value);
}

/// tests each branch's patterns in order, falling back to the `else` branch
bool lower_match_tests(CodeGen& cg, const ExecMatch& match, llvm::Value* subject,
                       std::optional<builtin_type> subject_bt,
                       llvm::ArrayRef<llvm::BasicBlock*> arm_bbs, llvm::BasicBlock* else_bb) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    for (HirSize i = 0; i < match.branches.len(); ++i) {
        for (const auto pidx :
             ctx.exec(ctx.exec_id(match.branches.get(i))).as<ExecMatchBranch>().patterns) {
            llvm::Value* matches = lower_pattern_test(cg, subject, subject_bt, ctx.exec_id(pidx));
            if (!matches) {
                return false;
            }
            llvm::BasicBlock* next_bb = detached_block(cg, "match.next");
            b.CreateCondBr(matches, arm_bbs[i], next_bb);
            enter_block(cg, next_bb);
        }
    }
    if (else_bb) {
        b.CreateBr(else_bb);
    } else {
        b.CreateUnreachable(); // exhaustive
    }
    return true;
}

llvm::Value* lower_match(CodeGen& cg, ExecId eid, const ExecMatch& match) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    MatchTargets targets{
        .end_bb = detached_block(cg, "match.end"), .result_ty = nullptr, .incoming = {}};
    if (match.result_tid.has_value()) {
        llvm::Type* ty = lower_type(cg, match.result_tid.as_id());
        if (!ty) {
            cg.report_unsupported(eid, "`match`es of this type");
            return nullptr;
        }
        if (!ty->isVoidTy()) {
            targets.result_ty = is_mem_type(ty) ? b.getPtrTy() : ty;
        }
    }

    // a variant is matched on its discriminant, anything else on its value
    llvm::Value* subject = nullptr;
    std::optional<builtin_type> subject_bt{};
    const auto maybe_tid = ctx.infer_type_from_exec(match.scrutinee);
    if (maybe_tid.has_value()
        && ctx.type(strip_deftypes(cg, maybe_tid.as_id())).holds<TypeVariant>()) {
        const auto variant = variant_of(cg, match.scrutinee);
        llvm::Value* addr = nullptr;
        if (variant && ctx.exec(match.scrutinee).holds<ExecAssignment>()) {
            const auto place = lower_place(cg, match.scrutinee); // materialized into a temp
            addr = place ? place->addr : nullptr;
        } else if (variant) {
            addr = aggregate_addr(cg, match.scrutinee);
        }
        if (!addr) {
            return nullptr;
        }
        subject = load_discriminant(cg, variant.value(), addr);
    } else {
        subject_bt = exec_builtin(cg, match.scrutinee);
        if (!subject_bt.has_value()) {
            cg.report_unsupported(eid, "`match`es on this type");
            return nullptr;
        }
        subject = lower_operand(cg, match.scrutinee);
        if (!subject) {
            return nullptr;
        }
    }

    llvm::SmallVector<llvm::BasicBlock*, 8> arm_bbs;
    llvm::BasicBlock* else_bb = nullptr;
    for (const auto bidx : match.branches) {
        arm_bbs.push_back(detached_block(cg, "match.arm"));
        if (ctx.exec(ctx.exec_id(bidx)).as<ExecMatchBranch>().patterns.len() == 0) {
            else_bb = arm_bbs.back();
        }
    }
    // dispatch with a `switch` when every pattern is an integer constant (always for variants)
    llvm::SmallVector<std::pair<llvm::ConstantInt*, llvm::BasicBlock*>, 8> cases;
    const auto collect_cases = [&]() -> bool {
        for (HirSize i = 0; i < match.branches.len(); ++i) {
            const ExecMatchBranch branch
                = ctx.exec(ctx.exec_id(match.branches.get(i))).as<ExecMatchBranch>();
            for (const auto pidx : branch.patterns) {
                const ExecId pattern = ctx.exec_id(pidx);
                auto* value
                    = ctx.exec(pattern).holds<ExecRange>()
                          ? nullptr
                          : llvm::dyn_cast_or_null<llvm::ConstantInt>(lower_value(cg, pattern));
                if (!value) {
                    return false;
                }
                cases.emplace_back(value, arm_bbs[i]);
            }
        }
        return true;
    };
    if (subject->getType()->isIntegerTy() && collect_cases()) {
        llvm::BasicBlock* default_bb = else_bb ? else_bb : detached_block(cg, "match.none");
        llvm::SwitchInst* sw = b.CreateSwitch(subject, default_bb, cases.size());
        llvm::SmallPtrSet<llvm::ConstantInt*, 8> seen; // the first branch with a value wins
        for (const auto& [value, bb] : cases) {
            if (seen.insert(value).second) {
                sw->addCase(value, bb);
            }
        }
        if (!else_bb) {
            enter_block(cg, default_bb);
            b.CreateUnreachable(); // exhaustive
        }
    } else if (!lower_match_tests(cg, match, subject, subject_bt, arm_bbs, else_bb)) {
        return nullptr;
    }

    // arms: every arm ends by yielding to `end_bb` or by leaving the match some other way
    cg.get_fn_state().matches.push_back(&targets);
    for (HirSize i = 0; i < match.branches.len(); ++i) {
        enter_block(cg, arm_bbs[i]);
        lower_value(cg, ctx.exec(ctx.exec_id(match.branches.get(i))).as<ExecMatchBranch>().body);
        if (cg.failed()) {
            cg.get_fn_state().matches.pop_back();
            return nullptr;
        }
        b.CreateUnreachable();
    }
    cg.get_fn_state().matches.pop_back();

    enter_block(cg, targets.end_bb);
    if (!targets.result_ty) {
        return nullptr;
    }
    if (targets.incoming.empty()) {
        return llvm::PoisonValue::get(targets.result_ty); // every arm diverges
    }
    llvm::PHINode* result = b.CreatePHI(targets.result_ty, targets.incoming.size());
    for (const auto& [value, bb] : targets.incoming) {
        result->addIncoming(value, bb);
    }
    return result;
}

llvm::Value* lower_yield(CodeGen& cg, ExecId eid, const ExecYield& yield) {
    auto& b = cg.get_builder();
    auto& matches = cg.get_fn_state().matches;
    if (matches.empty()) {
        cg.report_unsupported(eid, "`yield` outside of a `match`");
        return nullptr;
    }
    MatchTargets& target = *matches.back();
    if (yield.yield_value.has_value()) {
        llvm::Value* value = target.result_ty ? lower_operand(cg, yield.yield_value.as_id())
                                              : lower_value(cg, yield.yield_value.as_id());
        if (cg.failed()) {
            return nullptr;
        }
        if (target.result_ty) {
            if (value->getType() != target.result_ty) {
                cg.report_unsupported(eid, "yields whose type differs from the `match`'s");
                return nullptr;
            }
            target.incoming.emplace_back(value, b.GetInsertBlock());
        }
    }
    b.CreateBr(target.end_bb);
    continue_in_dead_block(cg);
    return nullptr;
}

llvm::Value* lower_range(CodeGen& cg, const ExecRange& range) {
    llvm::Value* start = lower_operand(cg, range.start);
    if (!start) {
        return nullptr;
    }
    llvm::Value* end = lower_operand(cg, range.end);
    return end ? make_pair(cg, start, end) : nullptr;
}

llvm::Value* lower_slice(CodeGen& cg, ExecId eid, const ExecSlice& slice) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();
    const Type& slice_ty = ctx.type(slice.slice_tid);
    // otherwise a `str`, so made of bytes
    llvm::Type* elem_ty = slice_ty.holds<TypeSlice>()
                              ? lower_type(cg, slice_ty.as<TypeSlice>().inner)
                              : b.getInt8Ty();
    if (!elem_ty || elem_ty->isVoidTy()) {
        cg.report_unsupported(eid, "slices of this type");
        return nullptr;
    }
    llvm::Value* ptr = lower_operand(cg, slice.base);
    if (!ptr) {
        return nullptr;
    }
    llvm::Value* len = nullptr;
    llvm::ArrayType* arr_ty = array_type_of(cg, slice.base);
    const bool from_ptr = ctx.type(ctx.infer_type_from_exec(slice.base).as_id()).holds<TypePtr>();
    if (arr_ty) {
        len = llvm::ConstantInt::get(cg.usize_type(), arr_ty->getNumElements());
    } else if (!from_ptr) {
        len = b.CreateExtractValue(ptr, 1);
        ptr = b.CreateExtractValue(ptr, 0);
    }
    if (slice.range.empty()) {
        return make_pair(cg, ptr, len);
    }
    const ExecRange range = ctx.exec(slice.range.as_id()).as<ExecRange>();
    llvm::Value* start = lower_operand(cg, range.start);
    llvm::Value* end = start ? lower_operand(cg, range.end) : nullptr;
    if (!end) {
        return nullptr;
    }
    llvm::Value* end_excl
        = range.inclusive ? b.CreateAdd(end, llvm::ConstantInt::get(end->getType(), 1)) : end;
    if (ctx.is_debug_build() && !(arr_ty && ctx.exec(slice.range.as_id()).compt)) {
        if (!len) {
            len = end_excl;
        }
        llvm::Value* past_len = from_ptr          ? b.getFalse()
                                : range.inclusive ? b.CreateICmpUGE(end, len)
                                                  : b.CreateICmpUGT(end, len);
        cg.emit_panic_if(
            b.CreateOr(b.CreateICmpUGT(start, end_excl), past_len), rt_panic::slice,
            {start, cg.str_global_for(ctx.symbol_id(range.inclusive ? "...=" : "...")), end, len},
            ctx.exec(eid).span);
    }
    return make_pair(cg, b.CreateInBoundsGEP(elem_ty, ptr, start), b.CreateSub(end_excl, start));
}

llvm::Value* lower_value_impl(CodeGen& cg, ExecId eid) {
    const auto unsupported = [&cg, eid](std::string_view what) -> llvm::Value* {
        cg.report_unsupported(eid, what);
        return nullptr;
    };

    const auto vs = Ovld{
        [&](const ExecComptConstant& t) -> llvm::Value* { return lower_compt_constant(cg, t); },
        [&](const ExecVariable& t) -> llvm::Value* { return lower_variable(cg, eid, t); },
        [&](const ExecMove& t) -> llvm::Value* {
            llvm::Value* value = lower_value(cg, t.exec);
            store_drop_flag(cg, t.drop_flag, false);
            return value;
        },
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
        [&](const ExecPanic& t) -> llvm::Value* { return lower_panic(cg, eid, t); },
        [&](const ExecBuiltinAccess& t) -> llvm::Value* { return lower_builtin_access(cg, t); },

        [&](const ExecFnCall& t) -> llvm::Value* { return lower_call(cg, eid, t); },
        [&](const ExecFnPtr& t) -> llvm::Value* { return lower_fn_ptr(cg, eid, t); },
        [&](const ExecBorrow& t) -> llvm::Value* {
            return lower_address_of(cg, t.borrowee, t.mut);
        },
        [&](const ExecAddrOf& t) -> llvm::Value* {
            return lower_address_of(cg, t.addressed, t.mut);
        },
        [&](const ExecDeref&) -> llvm::Value* { return load_place(cg, eid); },
        [&](const ExecListLiteral& t) -> llvm::Value* { return lower_list_literal(cg, eid, t); },
        [&](const ExecArrayInit& t) -> llvm::Value* { return lower_array_init(cg, eid, t); },
        [&](const ExecSubscript&) -> llvm::Value* { return load_place(cg, eid); },
        [&](const ExecRange& t) -> llvm::Value* { return lower_range(cg, t); },
        [&](const ExecStructInit& t) -> llvm::Value* { return lower_struct_init(cg, eid, t); },
        [&](const ExecYield& t) -> llvm::Value* { return lower_yield(cg, eid, t); },
        [&](const ExecUnionInit& t) -> llvm::Value* { return lower_union_init(cg, eid, t); },
        [&](const ExecVariantInit& t) -> llvm::Value* { return lower_variant_init(cg, eid, t); },
        [&](const ExecVariantFieldInit&) -> llvm::Value* {
            return unsupported("variant field inits");
        },
        [&](const ExecSlice& t) -> llvm::Value* { return lower_slice(cg, eid, t); },
        [&](const ExecMemberAccess&) -> llvm::Value* { return load_place(cg, eid); },
        [&](const ExecMatch& t) -> llvm::Value* { return lower_match(cg, eid, t); },
        [&](const ExecMatchBranch&) -> llvm::Value* { return unsupported("`match` branches"); },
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

void lower_exported_globals(CodeGen& cg) {
    Context& ctx = cg.get_hir_context();
    for (const DefId did : ctx.static_var_defs()) {
        if (cg.failed()) {
            return;
        }
        if (ctx.def(did).pub && has_static_storage(cg, did)) {
            std::ignore = global_for(cg, did);
        }
    }
}

void lower_entry_wrapper(CodeGen& cg, DefId main_did) {
    static constexpr uint64_t stack_args = 256;
    Context& ctx = cg.get_hir_context();
    const auto it = cg.get_functions().find(main_did.raw());
    if (it == cg.get_functions().end() || ctx.def(main_did).as<DefFunction>().params.is_empty()) {
        return;
    }
    auto& b = cg.get_builder();
    llvm::Module& mod = cg.get_llvm_mod();
    llvm::Type* ptr = b.getPtrTy();
    llvm::IntegerType* usize = cg.usize_type();
    llvm::StructType* str_ty = cg.fat_ptr_type();
    auto* fn = llvm::Function::Create(
        llvm::FunctionType::get(b.getInt32Ty(), {b.getInt32Ty(), ptr}, false),
        llvm::Function::ExternalLinkage, "main", mod);
    cg.get_fn_state().reset(fn, true, 0);
    b.SetCurrentDebugLocation(llvm::DebugLoc{});
    enter_block(cg, llvm::BasicBlock::Create(cg.get_llvm_context(), "entry", fn));

    llvm::Value* stack_buf = b.CreateAlloca(llvm::ArrayType::get(str_ty, stack_args));
    llvm::Value* argc = b.CreateZExt(fn->getArg(0), usize);
    llvm::Value* on_heap = b.CreateICmpUGT(argc, llvm::ConstantInt::get(usize, stack_args));
    llvm::BasicBlock* entry_bb = b.GetInsertBlock();
    llvm::BasicBlock* malloc_bb = detached_block(cg, "args.malloc");
    llvm::BasicBlock* cond_bb = detached_block(cg, "args.cond");
    llvm::BasicBlock* body_bb = detached_block(cg, "args.body");
    llvm::BasicBlock* done_bb = detached_block(cg, "args.done");
    b.CreateCondBr(on_heap, malloc_bb, cond_bb,
                   llvm::MDBuilder{cg.get_llvm_context()}.createUnlikelyBranchWeights());

    enter_block(cg, malloc_bb);
    llvm::Value* heap_buf = b.CreateCall(
        mod.getOrInsertFunction("malloc", ptr, usize),
        b.CreateMul(argc,
                    llvm::ConstantInt::get(usize, mod.getDataLayout().getTypeAllocSize(str_ty))));
    emit_null_panic(cg, heap_buf, "out of memory", ctx.def(main_did).span);
    llvm::BasicBlock* malloc_end_bb = b.GetInsertBlock();
    b.CreateBr(cond_bb);

    enter_block(cg, cond_bb);
    llvm::PHINode* buf = b.CreatePHI(ptr, 3);
    llvm::PHINode* i = b.CreatePHI(usize, 3);
    buf->addIncoming(stack_buf, entry_bb);
    buf->addIncoming(heap_buf, malloc_end_bb);
    i->addIncoming(llvm::ConstantInt::get(usize, 0), entry_bb);
    i->addIncoming(llvm::ConstantInt::get(usize, 0), malloc_end_bb);
    b.CreateCondBr(b.CreateICmpULT(i, argc), body_bb, done_bb);

    enter_block(cg, body_bb);
    llvm::Value* arg = b.CreateLoad(ptr, b.CreateInBoundsGEP(ptr, fn->getArg(1), i));
    b.CreateStore(
        make_pair(cg, arg, b.CreateCall(mod.getOrInsertFunction("strlen", usize, ptr), arg)),
        b.CreateInBoundsGEP(str_ty, buf, i));
    buf->addIncoming(buf, body_bb);
    i->addIncoming(b.CreateNUWAdd(i, llvm::ConstantInt::get(usize, 1)), body_bb);
    b.CreateBr(cond_bb);

    enter_block(cg, done_bb);
    llvm::Value* result = b.CreateCall(it->second, make_pair(cg, buf, argc));
    b.CreateCall(mod.getOrInsertFunction("free", b.getVoidTy(), ptr),
                 b.CreateSelect(on_heap, buf, llvm::ConstantPointerNull::get(b.getPtrTy())));
    b.CreateRet(result);
}

void declare_root_function(CodeGen& cg, DefId did, bool is_entry_main) {
    const Def& def = cg.get_hir_context().def(did);
    if (!is_runtime_function(cg, did) || def.as<DefFunction>().body.empty()) {
        return;
    }
    // C functions can also be used by name
    if (is_entry_main || def.abi == abi_lang::c
        || !llvm::GlobalValue::isLocalLinkage(linkage_for(cg, did))) {
        create_function(cg, did, is_entry_main);
    }
}

static llvm::Value* lower_c_param(CodeGen& cg, const CAbiValue& param, llvm::Function* fn,
                                  unsigned& arg_idx, llvm::StringRef name) {
    if (param.how == CAbiValue::pass::indirect) {
        llvm::Argument* arg = fn->getArg(arg_idx++);
        arg->setName(name);
        return arg;
    }
    auto& b = cg.get_builder();
    llvm::AllocaInst* slot = b.CreateAlloca(param.type, nullptr, name + ".addr");
    slot->setAlignment(storage_align(cg, param.type));
    if (param.how == CAbiValue::pass::ignore) {
        return slot;
    }
    llvm::SmallVector<llvm::Value*, 2> parts{};
    for (const auto& part : param.parts(cg.get_llvm_mod().getDataLayout())) {
        llvm::Argument* arg = fn->getArg(arg_idx++);
        arg->setName(part.second == 0 ? name.str() : (name + "." + llvm::Twine{part.second}).str());
        parts.push_back(arg);
    }
    store_c_parts(cg, param, parts, slot);
    return slot;
}

void lower_function(CodeGen& cg, DefId did, bool is_entry_main) {
    Context& ctx = cg.get_hir_context();
    auto& b = cg.get_builder();

    const auto fn_it = cg.get_functions().find(did.raw());
    if (fn_it == cg.get_functions().end() || !fn_it->second->empty()) {
        return;
    }
    llvm::Function* fn = fn_it->second;
    llvm::Type* ret_ty = fn->getReturnType();
    const DefFunction& fn_def = ctx.def(did).as<DefFunction>();
    if (fn_def.body.empty()) {
        return;
    }

    FnState& state = cg.get_fn_state();
    state.reset(fn, is_entry_main, fn_def.params.len() + fn_def.locals.len());
    begin_fn_debug_info(cg, did, fn);
    enter_block(cg, llvm::BasicBlock::Create(cg.get_llvm_context(), "entry", fn));

    const unsigned sret = fn->hasStructRetAttr() ? 1 : 0;
    state.sret = sret ? fn->getArg(0) : nullptr;
    const auto c_sig = is_c_function(cg, did) && !is_entry_main ? c_signature_for(cg, did)
                                                                : std::optional<CSignature>{};
    if (c_sig.has_value()) {
        state.c_ret = c_sig->ret;
    }
    unsigned c_arg_idx = sret;
    for (auto i = 0u; i < fn_def.params.len(); ++i) {
        const DefId param_did = ctx.def_id(fn_def.params.get(i));
        if (c_sig.has_value()) {
            llvm::Value* slot = lower_c_param(cg, c_sig->params[i], fn, c_arg_idx,
                                              cg.symbol_ref(ctx.def(param_did).name));
            state.local_slots[param_did.raw()] = Place{.addr = slot, .type = c_sig->params[i].type};
            declare_param_debug_info(cg, param_did, i + 1, slot);
            continue;
        }
        llvm::Argument* arg = fn->getArg(i + sret);
        arg->setName(cg.symbol_ref(ctx.def(param_did).name));
        llvm::Type* ty = lower_type(cg, ctx.def(param_did).as<DefVariable>().type_id);
        llvm::Value* slot = arg;
        if (!is_mem_type(ty)) {
            slot = b.CreateAlloca(ty, nullptr, arg->getName() + ".addr");
            b.CreateStore(arg, slot);
        }
        state.local_slots[param_did.raw()] = Place{.addr = slot, .type = ty};
        declare_param_debug_info(cg, param_did, i + 1, slot);
    }

    for (const auto lidx : fn_def.locals) {
        const DefId local_did = ctx.def_id(lidx);
        const Def& local = ctx.def(local_did);
        if (!local.holds<DefVariable>()
            || (local.compt && local.as<DefVariable>().compt_value.has_value())) {
            continue;
        }
        llvm::Type* ty = lower_type(cg, local.as<DefVariable>().type_id);
        if (!ty) {
            cg.report_unsupported_def(
                local_did, "locals of this type: "
                               + type_to_string_as_mentioned(ctx, local.as<DefVariable>().type_id));
            return;
        }
        if (!ty->isVoidTy()) {
            llvm::AllocaInst* slot = b.CreateAlloca(ty, nullptr, cg.symbol_ref(local.name));
            slot->setAlignment(
                std::max(storage_align(cg, ty),
                         llvm::Align{std::max<uint64_t>(local.alignment_preference, 1)}));
            state.local_slots[local_did.raw()] = Place{.addr = slot, .type = ty};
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
