//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/hir/context.hpp"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include <filesystem>
#include <system_error>

namespace codegen {

CodeGen::CodeGen(hir::Context& ctx, const bearc_args_t& args)
    : ctx{ctx}, args{args}, mod{std::make_unique<llvm::Module>("bear", llvm_ctx)},
      builder{llvm_ctx} {}

void CodeGen::build_main() {
    auto* i32 = builder.getInt32Ty();
    auto* main_ty = llvm::FunctionType::get(i32, false);
    auto* main_fn
        = llvm::Function::Create(main_ty, llvm::Function::ExternalLinkage, "main", mod.get());

    auto* entry = llvm::BasicBlock::Create(llvm_ctx, "entry", main_fn);
    builder.SetInsertPoint(entry);
    builder.CreateRet(builder.getInt32(0));
}

std::string CodeGen::object_path() const {
    if (args.output_file_name) {
        return args.output_file_name;
    }
    return std::filesystem::path{args.input_file_name}.filename().replace_extension(".o").string();
}

bool CodeGen::emit_object(const std::string& path) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    const llvm::Triple triple{llvm::sys::getDefaultTargetTriple()};
    mod->setTargetTriple(triple);

    std::string err;
    const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target) {
        llvm::errs() << "error: " << err << "\n";
        return true;
    }

    const llvm::TargetOptions opts;
    const std::unique_ptr<llvm::TargetMachine> tm{
        target->createTargetMachine(triple, "generic", "", opts, llvm::Reloc::PIC_)};
    mod->setDataLayout(tm->createDataLayout());

    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::path{path}.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            llvm::errs() << "error: could not create directory '" << parent.string()
                         << "': " << ec.message() << "\n";
            return true;
        }
    }

    llvm::raw_fd_ostream out{path, ec, llvm::sys::fs::OF_None};
    if (ec) {
        llvm::errs() << "error: could not open '" << path << "': " << ec.message() << "\n";
        return true;
    }

    llvm::legacy::PassManager pm;
    if (tm->addPassesToEmitFile(pm, out, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        llvm::errs() << "error: target cannot emit an object file\n";
        return true;
    }

    pm.run(*mod);
    out.flush();
    return false;
}

bool CodeGen::emit() {
    build_main();

    if (llvm::verifyModule(*mod, &llvm::errs())) {
        return true;
    }

    // TODO: decied to emit object or linked executable here based on output path
    if (emit_object(object_path())) {
        return true;
    }

    return ctx.error_count() != 0;
}

} // namespace codegen
