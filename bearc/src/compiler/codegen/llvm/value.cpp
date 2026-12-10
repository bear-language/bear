//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/ADT/APFloat.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalValue.h"
#include <cstdint>
#include <string_view>
#include <utility>

namespace codegen {

using hir::builtin_type;

llvm::Type* lower_builtin_type(CodeGen& cg, builtin_type type) {
    auto& llvm_ctx = cg.get_llvm_context();
    switch (type) {
    case builtin_type::u8:
    case builtin_type::i8:
    case builtin_type::charr:
        return llvm::Type::getInt8Ty(llvm_ctx);
    case builtin_type::u16:
    case builtin_type::i16:
        return llvm::Type::getInt16Ty(llvm_ctx);
    case builtin_type::u32:
    case builtin_type::i32:
        return llvm::Type::getInt32Ty(llvm_ctx);
    case builtin_type::u64:
    case builtin_type::i64:
        return llvm::Type::getInt64Ty(llvm_ctx);
    case builtin_type::f32:
        return llvm::Type::getFloatTy(llvm_ctx);
    case builtin_type::f64:
        return llvm::Type::getDoubleTy(llvm_ctx);
    case builtin_type::voidd:
        return llvm::Type::getVoidTy(llvm_ctx);
    case builtin_type::str:
        return cg.fat_ptr_type();
    case builtin_type::nullpointer:
        return llvm::PointerType::getUnqual(llvm_ctx);
    case builtin_type::boolean:
        return llvm::Type::getInt1Ty(llvm_ctx);
    }
    std::unreachable();
}

hir::TypeId strip_deftypes(CodeGen& cg, hir::TypeId tid) {
    const hir::Context& ctx = cg.get_hir_context();
    while (ctx.type(tid).holds<hir::TypeDeftype>()) {
        tid = ctx.type(tid).as<hir::TypeDeftype>().true_type;
    }
    return tid;
}

std::optional<builtin_type> builtin_of(CodeGen& cg, hir::TypeId tid) {
    const hir::Type* type = &cg.get_hir_context().type(strip_deftypes(cg, tid));
    if (type->holds<hir::TypeBuiltin>()) {
        return type->as<hir::TypeBuiltin>().type;
    }
    return std::nullopt;
}

llvm::Type* lower_type(CodeGen& cg, hir::TypeId tid) {
    const hir::Type& type = cg.get_hir_context().type(strip_deftypes(cg, tid));
    if (type.holds<hir::TypeBuiltin>()) {
        return lower_builtin_type(cg, type.as<hir::TypeBuiltin>().type);
    }
    if (type.holds<hir::TypePtr>() || type.holds<hir::TypeRef>() || type.holds<hir::TypeFnPtr>()) {
        return llvm::PointerType::getUnqual(cg.get_llvm_context());
    }
    if (type.holds<hir::TypeSlice>()) {
        return cg.fat_ptr_type();
    }
    if (type.holds<hir::TypeArr>()) {
        llvm::Type* inner = lower_type(cg, type.as<hir::TypeArr>().inner);
        return inner && !inner->isVoidTy()
                   ? llvm::ArrayType::get(inner, type.as<hir::TypeArr>().canonical_size)
                   : nullptr;
    }
    return nullptr;
}

llvm::FunctionType* lower_fn_type(CodeGen& cg, hir::IdSlice<hir::TypeId> param_types,
                                  hir::OptId<hir::TypeId> return_type,
                                  llvm::SmallVectorImpl<llvm::Type*>& param_tys,
                                  llvm::Type* default_ret_ty, bool variadic) {
    const hir::Context& ctx = cg.get_hir_context();
    param_tys.clear();
    for (const auto tidx : param_types) {
        llvm::Type* ty = lower_type(cg, ctx.type_id(tidx));
        if (!ty || ty->isVoidTy()) {
            return nullptr;
        }
        param_tys.push_back(ty->isArrayTy() ? llvm::PointerType::getUnqual(cg.get_llvm_context())
                                            : ty);
    }
    llvm::Type* ret_ty
        = return_type.has_value() ? lower_type(cg, return_type.as_id()) : default_ret_ty;
    if (!ret_ty) {
        return nullptr;
    }
    if (ret_ty->isArrayTy()) {
        param_tys.insert(param_tys.begin(), llvm::PointerType::getUnqual(cg.get_llvm_context()));
        ret_ty = llvm::Type::getVoidTy(cg.get_llvm_context());
    }
    return llvm::FunctionType::get(ret_ty, param_tys, variadic);
}

llvm::Constant* lower_compt_constant(CodeGen& cg, const hir::ExecComptConstant constant) {
    auto& mod = cg.get_llvm_mod();
    llvm::LLVMContext& lctx = mod.getContext();

    switch (constant.type_builtin()) {
    case builtin_type::u8:
        return int_constant(lctx, 8, constant.as<uint8_t>());
    case builtin_type::i8:
        return int_constant(lctx, 8, constant.as<int8_t>());
    case builtin_type::u16:
        return int_constant(lctx, 16, constant.as<uint16_t>());
    case builtin_type::i16:
        return int_constant(lctx, 16, constant.as<int16_t>());
    case builtin_type::u32:
        return int_constant(lctx, 32, constant.as<uint32_t>());
    case builtin_type::i32:
        return int_constant(lctx, 32, constant.as<int32_t>());
    case builtin_type::u64:
        return int_constant(lctx, 64, constant.as<uint64_t>());
    case builtin_type::i64:
        return int_constant(lctx, 64, constant.as<int64_t>());
    case builtin_type::charr:
        return int_constant(lctx, 8, static_cast<uint8_t>(constant.as<char>()));
    case builtin_type::f32:
        return llvm::ConstantFP::get(lctx, llvm::APFloat{constant.as<float>()});
    case builtin_type::f64:
        return llvm::ConstantFP::get(lctx, llvm::APFloat{constant.as<double>()});
    case builtin_type::str: {
        const hir::SymbolId sid = constant.as<hir::SymbolId>();
        llvm::GlobalVariable* global = cg.str_global_for(sid);
        llvm::IntegerType* len_type = cg.usize_type();
        return llvm::ConstantStruct::get(
            cg.fat_ptr_type(),
            {global, llvm::ConstantInt::get(len_type, cg.get_hir_context().symbol(sid).size())});
    }
    case builtin_type::nullpointer:
        return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(lctx));
    case builtin_type::boolean:
        return llvm::ConstantInt::getBool(lctx, constant.as<bool>());
    case builtin_type::voidd:
        break;
    }
    std::unreachable();
}

} // namespace codegen
