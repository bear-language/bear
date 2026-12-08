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
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/ArchiveWriter.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FileUtilities.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <system_error>

namespace codegen {

CodeGen::CodeGen(hir::Context& ctx, const bearc_args_t& args)
    : ctx{ctx}, args{args}, mod{std::make_unique<llvm::Module>("bear", llvm_ctx)},
      builder{llvm_ctx} {
    mod->setTargetTriple(llvm::Triple{llvm::sys::getDefaultTargetTriple()});
}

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

static std::string input_derived_name(const char* input_file_name, std::string_view prefix,
                                      std::string_view ext) {
    std::string name{prefix};
    name += std::filesystem::path{input_file_name}.stem().string();
    name += ext;
    return name;
}

std::string CodeGen::output_path(std::string_view default_prefix,
                                 std::string_view default_ext) const {
    if (args.output_file_name) {
        return args.output_file_name;
    }
    return input_derived_name(args.input_file_name, default_prefix, default_ext);
}

static bool ensure_parent_dirs(llvm::StringRef path) {
    const std::filesystem::path parent
        = std::filesystem::path{std::string_view{path}}.parent_path();
    if (parent.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        llvm::errs() << "error: could not create directory '" << parent.string()
                     << "': " << ec.message() << "\n";
        return true;
    }
    return false;
}

static std::optional<std::string> find_linker_driver() {
    if (const char* cc = std::getenv("CC"); cc && *cc) {
        if (auto found = llvm::sys::findProgramByName(cc)) {
            return *found;
        }
        llvm::errs() << "error: could not find $CC ('" << cc << "') to use for linking\n";
        return std::nullopt;
    }
    for (const char* name : {"cc", "clang", "gcc"}) {
        if (auto found = llvm::sys::findProgramByName(name)) {
            return *found;
        }
    }
    llvm::errs() << "error: could not find a C compiler to link with (tried cc, clang, gcc)\n";
    return std::nullopt;
}

bool CodeGen::link(llvm::StringRef obj_path, llvm::StringRef out_path) const {
    const auto driver = find_linker_driver();
    if (!driver) {
        return true;
    }
    if (ensure_parent_dirs(out_path)) {
        return true;
    }

    llvm::SmallVector<llvm::StringRef, 8> argv{*driver, obj_path};
    if (mod->getTargetTriple().isWindowsGNUEnvironment()) {
        argv.append({"-static", "-static-libgcc"});
    }
    argv.append({"-o", out_path});

    std::string err;
    const int rc = llvm::sys::ExecuteAndWait(*driver, argv, std::nullopt, {}, 0, 0, &err);
    if (rc < 0) {
        llvm::errs() << "error: could not run linker '" << *driver << "': " << err << "\n";
        return true;
    }
    if (rc != 0) {
        llvm::errs() << "error: linker '" << *driver << "' exited with code " << rc << "\n";
        return true;
    }
    return false;
}

bool CodeGen::emit_object_to(llvm::raw_pwrite_stream& out) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();

    const llvm::Triple& triple = mod->getTargetTriple();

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

    llvm::legacy::PassManager pm;
    if (tm->addPassesToEmitFile(pm, out, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        llvm::errs() << "error: target cannot emit an object file\n";
        return true;
    }

    pm.run(*mod);
    out.flush();
    return false;
}

bool CodeGen::emit_object(llvm::StringRef path) {
    if (ensure_parent_dirs(path)) {
        return true;
    }

    std::error_code ec;
    llvm::raw_fd_ostream out{path, ec, llvm::sys::fs::OF_None};
    if (ec) {
        llvm::errs() << "error: could not open '" << path << "': " << ec.message() << "\n";
        return true;
    }

    return emit_object_to(out);
}

bool CodeGen::emit_archive(llvm::StringRef path) {
    llvm::SmallVector<char, 0> obj_buf;
    llvm::raw_svector_ostream obj_out{obj_buf};
    if (emit_object_to(obj_out)) {
        return true;
    }

    if (ensure_parent_dirs(path)) {
        return true;
    }

    const std::string member_name = input_derived_name(args.input_file_name, "", ".o");
    const llvm::NewArchiveMember member{
        llvm::MemoryBufferRef{llvm::StringRef{obj_buf.data(), obj_buf.size()}, member_name}};

    if (llvm::Error err = llvm::writeArchive(
            path, member, llvm::SymtabWritingMode::NormalSymtab,
            llvm::object::Archive::getDefaultKindForTriple(mod->getTargetTriple()), true, false)) {
        llvm::errs() << "error: could not write archive '" << path
                     << "': " << llvm::toString(std::move(err)) << "\n";
        return true;
    }
    return false;
}

bool CodeGen::emit_executable() {
    llvm::SmallString<128> obj_path;
    if (const std::error_code ec = llvm::sys::fs::createTemporaryFile("bear", "o", obj_path)) {
        llvm::errs() << "error: could not create a temporary object file: " << ec.message() << "\n";
        return true;
    }
    const llvm::FileRemover obj_remover{obj_path};

    const std::string_view exe_ext = mod->getTargetTriple().isOSWindows() ? ".exe" : "";

    return emit_object(obj_path) || link(obj_path, output_path("", exe_ext));
}

bool CodeGen::emit() {
    const bool lib = args.flags[CLI_FLAG_LIB];
    if (!lib) {
        build_main();
    }

    if (llvm::verifyModule(*mod, &llvm::errs())) {
        return true;
    }

    bool failed{};
    if (args.flags[CLI_FLAG_EMIT_OBJ]) {
        failed = emit_object(output_path("", ".o"));
    } else if (lib) {
        failed = emit_archive(output_path("lib", ".a"));
    } else {
        failed = emit_executable();
    }

    return failed || ctx.error_count() != 0;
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
