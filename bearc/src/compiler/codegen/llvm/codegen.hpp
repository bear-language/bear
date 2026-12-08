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
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <string>
#include <string_view>

#ifndef BEARC_COMPILER_BACKENDS_LLVM_HPP
#define BEARC_COMPILER_BACKENDS_LLVM_HPP

namespace codegen {

using StrGlobalCache = llvm::DenseMap<hir::HirId, llvm::GlobalVariable*>;

class CodeGen {
    hir::Context& ctx;
    const bearc_args_t& args;
    llvm::LLVMContext llvm_ctx;
    std::unique_ptr<llvm::Module> mod;
    llvm::IRBuilder<> builder;
    StrGlobalCache str_globals;

    void build_main();
    // TODO: this is a placeholder
    llvm::Value* main_return_value();
    std::string output_path(std::string_view default_prefix, std::string_view default_ext) const;
    bool emit_object_to(llvm::raw_pwrite_stream& out);
    bool emit_object(llvm::StringRef path);
    bool emit_archive(llvm::StringRef path);
    bool emit_executable();
    bool link(llvm::StringRef obj_path, llvm::StringRef out_path) const;

  public:
    CodeGen(hir::Context& ctx, const bearc_args_t& args);
    CodeGen(const CodeGen&) = delete;
    auto& operator=(const CodeGen&) = delete;
    // emit ouput files for this CodeGen (based on the hir::Context from which this CodeGen was
    // created)
    // - returns true on failure, else false
    bool emit();

    [[nodiscard]] llvm::IntegerType* usize_type() {
        return llvm::Type::getIntNTy(llvm_ctx, ctx.register_size_bytes() * 8);
    }

    [[nodiscard]] llvm::StructType* str_type() {
        return llvm::StructType::get(llvm_ctx,
                                     {llvm::PointerType::getUnqual(llvm_ctx), usize_type()});
    }

    // gets the LLVM context associated with this CodeGen
    [[nodiscard]] llvm::LLVMContext& get_llvm_context() { return llvm_ctx; }

    // gets the hir::Context associated with this CodeGen
    [[nodiscard]] hir::Context& get_hir_context() { return ctx; }

    // gets the LLVM module for this CodeGen
    [[nodiscard]] llvm::Module& get_llvm_mod() { return *mod; }

    // gets the `str` corresponding to this sid
    [[nodiscard]] llvm::GlobalVariable* str_global_for(hir::SymbolId sid);
};

} // namespace codegen

#endif
