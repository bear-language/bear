//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_CODEGEN_LLVM_SPLIT_HPP
#define BEARC_COMPILER_CODEGEN_LLVM_SPLIT_HPP

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBufferRef.h"
#include <memory>
#include <optional>

namespace codegen {

/// each definition's part, in module order
struct ModuleSplit {
    llvm::SmallVector<unsigned, 0> functions;
    // nullopt if it's copied into each part that uses it
    llvm::SmallVector<std::optional<unsigned>, 0> globals;
};

/// locals used across parts become hidden symbols, renamed with `local_suffix`
[[nodiscard]] ModuleSplit split_module(llvm::Module& mod, unsigned part_cnt,
                                       llvm::StringRef local_suffix);

/// null on failure
[[nodiscard]] std::unique_ptr<llvm::Module> load_part(llvm::MemoryBufferRef bitcode,
                                                      llvm::LLVMContext& llvm_ctx,
                                                      const ModuleSplit& split, unsigned part);

} // namespace codegen

#endif
