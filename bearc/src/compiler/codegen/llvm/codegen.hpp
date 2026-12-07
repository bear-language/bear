//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "cli/args.h"
#include "compiler/hir/context.hpp"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include <memory>
#include <string>

#ifndef BEARC_COMPILER_BACKENDS_LLVM_HPP
#define BEARC_COMPILER_BACKENDS_LLVM_HPP

namespace codegen {
class CodeGen {
    hir::Context& ctx;
    const bearc_args_t& args;
    llvm::LLVMContext llvm_ctx;
    std::unique_ptr<llvm::Module> mod;
    llvm::IRBuilder<> builder;

    void build_main();
    std::string object_path() const;
    bool emit_object(const std::string& path);

  public:
    CodeGen(hir::Context& ctx, const bearc_args_t& args);
    // returns true on failure, else false
    bool emit();
};
} // namespace codegen

#endif
