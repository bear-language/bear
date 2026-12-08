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
#include "llvm/IR/Constant.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"

namespace codegen {

template <typename T>
llvm::Constant* int_constant(llvm::LLVMContext& lctx, unsigned bits, T value) {
    return llvm::ConstantInt::get(llvm::Type::getIntNTy(lctx, bits), static_cast<uint64_t>(value),
                                  std::is_signed_v<T>);
}

[[nodiscard]] llvm::Type* lower_builtin_type(CodeGen& cg, hir::builtin_type type);

[[nodiscard]] llvm::Constant* lower_compt_constant(CodeGen& cg, hir::ExecComptConstant constant);

} // namespace codegen

#endif
