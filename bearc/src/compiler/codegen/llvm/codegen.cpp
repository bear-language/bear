//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/exec.hpp"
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

llvm::Value* CodeGen::main_return_value() {
    const auto maybe_main = ctx.find_main_function();
    if (maybe_main.empty()) {
        return builder.getInt32(0);
    }

    const auto& main_def = ctx.def(maybe_main.as_id()).as<hir::DefFunction>();
    if (main_def.body.empty()) {
        return builder.getInt32(0);
    }

    const hir::Exec& body = ctx.exec(main_def.body.as_id());
    if (!body.holds<hir::ExecBlock>()) {
        return builder.getInt32(0);
    }

    for (const auto eidx : ctx.block(body.as<hir::ExecBlock>().block_id).execs) {
        const hir::Exec& exec = ctx.exec(eidx);
        if (!exec.holds<hir::ExecReturn>()) {
            continue;
        }
        const auto ret_val = exec.as<hir::ExecReturn>().return_value;
        if (ret_val.empty()) {
            break;
        }
        const hir::Exec& ret_exec = ctx.exec(ret_val.as_id());
        if (ret_exec.holds<hir::ExecComptConstant>()) {
            return lower_compt_constant(*this, ret_exec.as<hir::ExecComptConstant>());
        }
        break;
    }

    return builder.getInt32(0);
}

void CodeGen::build_main() {
    auto* i32 = builder.getInt32Ty();
    auto* main_ty = llvm::FunctionType::get(i32, false);
    auto* main_fn
        = llvm::Function::Create(main_ty, llvm::Function::ExternalLinkage, "main", mod.get());

    auto* entry = llvm::BasicBlock::Create(llvm_ctx, "entry", main_fn);
    builder.SetInsertPoint(entry);
    builder.CreateRet(main_return_value());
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

llvm::GlobalVariable* CodeGen::str_global_for(hir::SymbolId sid) {
    auto [it, inserted] = str_globals.try_emplace(sid.raw(), nullptr);
    if (!inserted) {
        return it->second;
    }

    const std::string_view str = ctx.symbol(sid);
    llvm::Constant* init = llvm::ConstantDataArray::getString(
        llvm_ctx, llvm::StringRef{str.data(), str.size()}, true);

    auto* global = new llvm::GlobalVariable(*mod, init->getType(), true,
                                            llvm::GlobalValue::PrivateLinkage, init, ".str");
    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    global->setAlignment(llvm::Align{1});

    it->second = global;
    return global;
}

} // namespace codegen
