//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_CODEGEN_LLVM_VALUE_HPP
#define BEARC_COMPILER_CODEGEN_LLVM_VALUE_HPP

#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constant.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include <optional>

namespace codegen {

template <typename T>
llvm::Constant* int_constant(llvm::LLVMContext& lctx, unsigned bits, T value) {
    return llvm::ConstantInt::get(llvm::Type::getIntNTy(lctx, bits), static_cast<uint64_t>(value),
                                  std::is_signed_v<T>);
}

[[nodiscard]] llvm::Type* lower_builtin_type(CodeGen& cg, hir::builtin_type type);

[[nodiscard]] hir::TypeId strip_deftypes(CodeGen& cg, hir::TypeId tid);

[[nodiscard]] std::optional<hir::builtin_type> builtin_of(CodeGen& cg, hir::TypeId tid);

[[nodiscard]] llvm::Type* lower_type(CodeGen& cg, hir::TypeId tid);

[[nodiscard]] const LoweredStruct* lower_struct(CodeGen& cg, hir::TypeId tid);

[[nodiscard]] llvm::StructType* lower_union(CodeGen& cg, hir::TypeId tid);

/// `{ [payload], discriminant }`, laid out to match the hir's variant layout
[[nodiscard]] llvm::StructType* lower_variant(CodeGen& cg, hir::TypeId tid);

/// alignment for a variable, which may be over llvm's idea of its type's, e.g. with `alignas`
[[nodiscard]] llvm::Align storage_align(CodeGen& cg, llvm::Type* ty);

/// whether a type's values have nothing to copy
[[nodiscard]] bool is_empty_type(CodeGen& cg, llvm::Type* ty);

[[nodiscard]] inline bool is_mem_type(llvm::Type* ty) {
    return ty->isArrayTy() || (ty->isStructTy() && !llvm::cast<llvm::StructType>(ty)->isLiteral());
}

[[nodiscard]] llvm::FunctionType* lower_fn_type(CodeGen& cg, hir::IdSlice<hir::TypeId> param_types,
                                                hir::OptId<hir::TypeId> return_type,
                                                llvm::SmallVectorImpl<llvm::Type*>& param_tys,
                                                llvm::Type* default_ret_ty, bool variadic = false);

[[nodiscard]] constexpr bool builtin_is_signed_int(hir::builtin_type type) {
    switch (type) {
    case hir::builtin_type::i8:
    case hir::builtin_type::i16:
    case hir::builtin_type::i32:
    case hir::builtin_type::i64:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] constexpr bool builtin_is_float(hir::builtin_type type) {
    return type == hir::builtin_type::f32 || type == hir::builtin_type::f64;
}

[[nodiscard]] llvm::Constant* lower_compt_constant(CodeGen& cg, hir::ExecComptConstant constant);

} // namespace codegen

#endif
