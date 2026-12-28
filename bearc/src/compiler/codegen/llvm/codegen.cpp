//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/debug_info.hpp"
#include "compiler/codegen/llvm/exec.hpp"
#include "compiler/codegen/llvm/split.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/exec.hpp"
#include "utils/stack.hpp"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/ArchiveWriter.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FileUtilities.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/thread.h"
#include "llvm/Support/xxhash.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>
#include <array>
#include <atomic>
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
    llvm_ctx.setDiscardValueNames(!args.flags[CLI_FLAG_EMIT_LLVM]);
    mod->setTargetTriple(ctx.target());
}

bool CodeGen::init_target() {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
#ifdef BEARC_TARGET_X86
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
#endif
#ifdef BEARC_TARGET_AARCH64
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
#endif

    const llvm::Triple& triple = mod->getTargetTriple();

    std::string err;
    target = llvm::TargetRegistry::lookupTarget(triple, err);
    if (!target) {
        llvm::errs() << "error: bearc wasn't built with support for " << triple.getArchName()
                     << " (target: " << triple.str() << ")\n";
        return true;
    }
    target_machine = make_target_machine();
    mod->setDataLayout(target_machine->createDataLayout());
    return false;
}

std::unique_ptr<llvm::TargetMachine> CodeGen::make_target_machine() const {
    static constexpr std::array cg_opt_levels{
        llvm::CodeGenOptLevel::None, llvm::CodeGenOptLevel::Less, llvm::CodeGenOptLevel::Default,
        llvm::CodeGenOptLevel::Aggressive};
    const llvm::TargetOptions opts;
    std::unique_ptr<llvm::TargetMachine> tm{
        target->createTargetMachine(mod->getTargetTriple(), "generic", "", opts, llvm::Reloc::PIC_,
                                    std::nullopt, cg_opt_levels.at(args.opt_level))};
    // use FastISel, it's faster
    if (args.opt_level == 0 && mod->getTargetTriple().isAArch64()) {
        tm->setGlobalISel(false);
    }
    return tm;
}

void CodeGen::lower_functions() {
    const auto maybe_main = building_lib() ? hir::OptId<hir::DefId>{} : ctx.find_main_function();
    const auto is_entry_main = [&maybe_main](hir::DefId did) {
        return maybe_main.has_value() && maybe_main.as_id() == did;
    };
    for (const hir::DefId did : ctx.function_defs()) {
        declare_root_function(*this, did, is_entry_main(did));
    }
    lower_exported_globals(*this);
    // grows as it's lowered
    for (size_t i = 0; i < functions_to_lower.size(); ++i) {
        if (lowering_failed) {
            return;
        }
        const hir::DefId did = functions_to_lower[i];
        lower_function(*this, did, is_entry_main(did));
    }
    if (maybe_main.has_value() && !lowering_failed) {
        lower_entry_wrapper(*this, maybe_main.as_id());
    }
}

void CodeGen::report_unsupported(hir::ExecId eid, std::string_view what) {
    report_unsupported_at(ctx.exec(eid).span, what);
}

void CodeGen::report_unsupported_def(hir::DefId did, std::string_view what) {
    report_unsupported_at(ctx.def(did).span, what);
}

void CodeGen::report_unsupported_at(hir::Span span, std::string_view what) {
    lowering_failed = true;
    ctx.emplace_diagnostic_with_message_value(
        span, hir::diag_code::codegen_does_not_yet_support, hir::diag_type::error,
        hir::DiagnosticSymbolAfterMessageNoQuotes{.sid = ctx.symbol_id(what)});
}

llvm::FunctionCallee CodeGen::memcmp_fn() {
    auto* ptr = llvm::PointerType::getUnqual(llvm_ctx);
    return mod->getOrInsertFunction(
        "memcmp", llvm::FunctionType::get(builder.getInt32Ty(), {ptr, ptr, usize_type()}, false));
}

void CodeGen::emit_trap_if(llvm::Value* cond) {
    if (const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(cond);
        constant && constant->isZero()) {
        return;
    }
    llvm::BasicBlock* trap_bb = ctx.is_debug_build() ? nullptr : fn_state.trap_bb;
    if (!trap_bb) {
        trap_bb = llvm::BasicBlock::Create(llvm_ctx, "trap", fn_state.fn);
        llvm::IRBuilder<> trap_builder{trap_bb};
        auto* trap = llvm::cast<llvm::CallInst>(trap_builder.CreateIntrinsic(
            llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{}, llvm::ArrayRef<llvm::Value*>{}));
        trap_builder.CreateUnreachable();
        if (ctx.is_debug_build()) {
            trap->setDebugLoc(builder.getCurrentDebugLocation());
            trap->addFnAttr(llvm::Attribute::NoMerge);
        } else {
            fn_state.trap_bb = trap_bb;
        }
    }
    auto* cont_bb = llvm::BasicBlock::Create(llvm_ctx, "cont", fn_state.fn);
    builder.CreateCondBr(cond, trap_bb, cont_bb,
                         llvm::MDBuilder{llvm_ctx}.createUnlikelyBranchWeights());
    builder.SetInsertPoint(cont_bb);
}

llvm::Function* CodeGen::panic_fn(rt_panic kind, llvm::ArrayRef<llvm::Value*> args) {
    llvm::Function*& fn = panic_fns[std::to_underlying(kind)];
    if (fn) {
        return fn;
    }
    static constexpr std::array<const char*, std::to_underlying(rt_panic::count)> names{
        "bear.panic", "bear.panic.todo", "bear.panic.bounds", "bear.panic.slice"};
    static constexpr std::array<const char*, std::to_underlying(rt_panic::count)> fmts{
        "%.*s", "unresolved todo: %.*s", "index out of bounds: the len is %zu but the index is %zu",
        "slice range %zu%s%zu is invalid for len %zu"};
    const auto k = std::to_underlying(kind);
    llvm::Type* ptr = builder.getPtrTy();
    llvm::Type* i32 = builder.getInt32Ty();

    llvm::SmallVector<llvm::Type*, 6> params;
    for (llvm::Value* arg : args) {
        params.push_back(arg->getType());
    }
    params.push_back(ptr);
    fn = llvm::Function::Create(llvm::FunctionType::get(builder.getVoidTy(), params, false),
                                llvm::GlobalValue::LinkOnceODRLinkage, names[k], *mod);
    fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
    if (mod->getTargetTriple().supportsCOMDAT()) {
        fn->setComdat(mod->getOrInsertComdat(names[k]));
    }
    fn->setDoesNotReturn();
    fn->setDoesNotThrow();
    fn->addFnAttr(llvm::Attribute::Cold);
    fn->addFnAttr(llvm::Attribute::NoInline);

    llvm::IRBuilder<> b{llvm::BasicBlock::Create(llvm_ctx, "", fn)};
    const llvm::Triple& triple = mod->getTargetTriple();
    llvm::Value* stream
        = triple.isOSWindows()
              ? static_cast<llvm::Value*>(b.CreateCall(
                    mod->getOrInsertFunction("__acrt_iob_func", ptr, i32), b.getInt32(2)))
              : b.CreateLoad(
                    ptr, mod->getOrInsertGlobal(triple.isOSDarwin() ? "__stderrp" : "stderr", ptr));
    llvm::SmallVector<llvm::Value*, 12> fprintf_args{
        stream,
        b.CreateGlobalString((llvm::Twine{"panic: "} + fmts[k] + "\n  --> %.*s:%u:%u\n").str())};
    for (auto i = 0u; i < args.size(); ++i) {
        fprintf_args.push_back(fn->getArg(i));
    }
    auto* loc_ty = llvm::StructType::get(llvm_ctx, {i32, ptr, i32, i32});
    for (auto i = 0u; i < loc_ty->getNumElements(); ++i) {
        fprintf_args.push_back(b.CreateLoad(loc_ty->getElementType(i),
                                            b.CreateStructGEP(loc_ty, fn->getArg(args.size()), i)));
    }
    b.CreateCall(mod->getOrInsertFunction("fflush", i32, ptr), llvm::ConstantPointerNull::get(ptr));
    b.CreateCall(
        mod->getOrInsertFunction("fprintf", llvm::FunctionType::get(i32, {ptr, ptr}, true)),
        fprintf_args);
    b.CreateCall(mod->getOrInsertFunction("abort", b.getVoidTy()))->setDoesNotReturn();
    b.CreateUnreachable();
    return fn;
}

void CodeGen::emit_panic(rt_panic kind, llvm::ArrayRef<llvm::Value*> args, hir::Span span) {
    const std::string_view file = span.is_generated() ? "" : ctx.file_name(span.file_id);
    llvm::Constant* loc_init = llvm::ConstantStruct::getAnon(
        {builder.getInt32(file.size()), str_global_for(ctx.symbol_id(file)),
         builder.getInt32(span.is_generated() ? 0 : span.line + 1),
         builder.getInt32(span.is_generated() ? 0 : span.col + 1)});
    auto* loc = new llvm::GlobalVariable(*mod, loc_init->getType(), true,
                                         llvm::GlobalValue::PrivateLinkage, loc_init, ".loc");
    loc->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);

    llvm::SmallVector<llvm::Value*, 6> call_args{args};
    call_args.push_back(loc);
    builder.CreateCall(panic_fn(kind, args), call_args)->setDoesNotReturn();
    builder.CreateUnreachable();
}

void CodeGen::emit_panic_if(llvm::Value* cond, rt_panic kind, llvm::ArrayRef<llvm::Value*> args,
                            hir::Span span) {
    if (const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(cond);
        constant && constant->isZero()) {
        return;
    }
    auto* panic_bb = llvm::BasicBlock::Create(llvm_ctx, "panic", fn_state.fn);
    auto* cont_bb = llvm::BasicBlock::Create(llvm_ctx, "cont", fn_state.fn);
    builder.CreateCondBr(cond, panic_bb, cont_bb,
                         llvm::MDBuilder{llvm_ctx}.createUnlikelyBranchWeights());
    builder.SetInsertPoint(panic_bb);
    emit_panic(kind, args, span);
    builder.SetInsertPoint(cont_bb);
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

static bool is_clang(llvm::StringRef driver) {
    return llvm::sys::path::filename(driver).contains("clang");
}

static std::optional<std::string> find_cross_linker_driver(const std::string& target) {
    for (const std::string& name : {target + "-gcc", target + "-clang", std::string{"clang"}}) {
        if (auto found = llvm::sys::findProgramByName(name)) {
            return *found;
        }
    }
    llvm::errs() << "error: could not find a C compiler to link for " << target << " with (tried "
                 << target << "-gcc, " << target << "-clang, clang)\n";
    return std::nullopt;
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

/// user objects come first cuz linkers only pull what's needed so far out of the libraries
static void append_link_args(llvm::SmallVectorImpl<std::string>& out, const bearc_args_t& args) {
    const llvm::ArrayRef<cli_link_arg_t> link_args{args.link_args, args.link_arg_cnt};
    for (const auto& arg : link_args) {
        if (arg.kind == CLI_LINK_ARG_OBJECT) {
            out.emplace_back(arg.value);
        }
    }
    for (const auto& arg : link_args) {
        switch (arg.kind) {
        case CLI_LINK_ARG_OBJECT:
            break;
        case CLI_LINK_ARG_LIB_DIR:
            out.push_back(std::string{"-L"} + arg.value);
            break;
        case CLI_LINK_ARG_LIB:
            out.push_back(std::string{"-l"} + arg.value);
            break;
        case CLI_LINK_ARG_LIBRARY:
        case CLI_LINK_ARG_RAW:
            out.emplace_back(arg.value);
            break;
        }
    }
}

bool CodeGen::link(llvm::ArrayRef<std::string> obj_paths, llvm::StringRef out_path,
                   bool relocatable) const {
    const bool cross = args.target && is_cross_target(mod->getTargetTriple());
    const char* cc = std::getenv("CC");
    const auto driver
        = cross && !(cc && *cc) ? find_cross_linker_driver(args.target) : find_linker_driver();
    if (!driver) {
        return true;
    }
    if (ensure_parent_dirs(out_path)) {
        return true;
    }

    llvm::SmallVector<llvm::StringRef, 8> argv{*driver};
    const std::string target_arg = "--target=" + mod->getTargetTriple().str();
    if (cross && is_clang(*driver)) {
        argv.push_back(target_arg);
    }
    if (relocatable) {
        argv.append({"-r", "-nostdlib"});
    }
    argv.append(obj_paths.begin(), obj_paths.end());
    llvm::SmallVector<std::string> link_args{};
    if (!relocatable) {
        append_link_args(link_args, args);
        argv.append(link_args.begin(), link_args.end());
        if (mod->getTargetTriple().isWindowsGNUEnvironment()) {
            argv.append({"-static", "-static-libgcc"});
        }
        argv.push_back("-lm");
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

// mirrors clang's EmitAssemblyHelper::RunOptimizationPipeline w/ the driver's default tuning
void CodeGen::optimize() {
    static constexpr std::array levels{llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1,
                                       llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3};
    const llvm::OptimizationLevel level = levels.at(args.opt_level);

    llvm::PipelineTuningOptions pto;
    pto.LoopUnrolling = args.opt_level > 1;
    pto.LoopInterleaving = args.opt_level > 1;
    pto.LoopVectorization = args.opt_level > 1;
    pto.SLPVectorization = args.opt_level > 1;

    llvm::LoopAnalysisManager lam;
    llvm::FunctionAnalysisManager fam;
    llvm::CGSCCAnalysisManager cgam;
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb{target_machine.get(), pto};

    const llvm::TargetLibraryInfoImpl tlii{mod->getTargetTriple()};
    fam.registerPass([&tlii] { return llvm::TargetLibraryAnalysis{tlii}; });

    pb.registerModuleAnalyses(mam);
    pb.registerCGSCCAnalyses(cgam);
    pb.registerFunctionAnalyses(fam);
    pb.registerLoopAnalyses(lam);
    pb.crossRegisterProxies(lam, fam, cgam, mam);

    llvm::ModulePassManager mpm = level == llvm::OptimizationLevel::O0
                                      ? pb.buildO0DefaultPipeline(level)
                                      : pb.buildPerModuleDefaultPipeline(level);
    mpm.run(*mod, mam);
}

static std::string unique_local_suffix(const char* input_file_name) {
    std::error_code ec;
    const std::filesystem::path path = std::filesystem::absolute(input_file_name, ec);
    return "." + llvm::utohexstr(llvm::xxh3_64bits(ec ? input_file_name : path.string()), true);
}

static bool emit_object_to(llvm::TargetMachine& tm, llvm::Module& m, llvm::raw_pwrite_stream& out) {
    llvm::legacy::PassManager pm;
    if (tm.addPassesToEmitFile(pm, out, nullptr, llvm::CodeGenFileType::ObjectFile)) {
        llvm::errs() << "error: target cannot emit an object file\n";
        return true;
    }
    pm.run(m);
    return false;
}

/// one object per part, emitted in parallel
bool CodeGen::emit_objects(llvm::SmallVectorImpl<llvm::SmallVector<char, 0>>& objs) {
    static constexpr size_t MIN_FNS_PER_PART = 256;
    const size_t fn_cnt
        = llvm::count_if(*mod, [](const llvm::Function& f) { return !f.isDeclaration(); });
    const size_t max_parts = args.flags[CLI_FLAG_SINGLE_THREAD]
                                 ? 1
                                 : std::max(1u, llvm::thread::hardware_concurrency());
    const unsigned part_cnt = std::clamp<size_t>(fn_cnt / MIN_FNS_PER_PART, 1, max_parts);
    if (part_cnt == 1) {
        llvm::raw_svector_ostream out{objs.emplace_back()};
        return emit_object_to(*target_machine, *mod, out);
    }

    const ModuleSplit split = split_module(
        *mod, part_cnt, building_for_linking() ? unique_local_suffix(args.input_file_name) : "");

    // contexts aren't thread safe, so each part gets its own
    llvm::SmallVector<char, 0> bitcode;
    {
        llvm::BitcodeWriter writer{bitcode};
        writer.writeModule(*mod);
        writer.writeStrtab();
    }
    objs.resize(part_cnt);
    llvm::SmallVector<llvm::thread> threads{};
    std::atomic<bool> failed{false};
    for (auto part = 0u; part < part_cnt; ++part) {
        threads.emplace_back(utils::COMPILER_THREAD_STACK, [&, part] {
            llvm::LLVMContext part_ctx;
            const auto part_mod = load_part(
                llvm::MemoryBufferRef{llvm::StringRef{bitcode.data(), bitcode.size()}, "part"},
                part_ctx, split, part);
            if (!part_mod) {
                failed = true;
                return;
            }
            llvm::raw_svector_ostream out{objs[part]};
            if (emit_object_to(*make_target_machine(), *part_mod, out)) {
                failed = true;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    return failed;
}

static bool write_file(llvm::StringRef path, llvm::ArrayRef<char> bytes) {
    std::error_code ec;
    llvm::raw_fd_ostream out{path, ec, llvm::sys::fs::OF_None};
    if (ec) {
        llvm::errs() << "error: could not open '" << path << "': " << ec.message() << "\n";
        return true;
    }
    out.write(bytes.data(), bytes.size());
    return false;
}

/// writes `objs` to temporary files, appending their paths to `paths`
static bool write_temp_objects(llvm::ArrayRef<llvm::SmallVector<char, 0>> objs,
                               llvm::SmallVectorImpl<std::string>& paths) {
    for (const auto& obj : objs) {
        llvm::SmallString<128> path;
        if (const std::error_code ec = llvm::sys::fs::createTemporaryFile("bear", "o", path)) {
            llvm::errs() << "error: could not create a temporary object file: " << ec.message()
                         << "\n";
            return true;
        }
        paths.emplace_back(path);
        if (write_file(path, obj)) {
            return true;
        }
    }
    return false;
}

bool CodeGen::emit_llvm_ir(llvm::StringRef path) {
    if (ensure_parent_dirs(path)) {
        return true;
    }

    std::error_code ec;
    llvm::raw_fd_ostream out{path, ec, llvm::sys::fs::OF_Text};
    if (ec) {
        llvm::errs() << "error: could not open '" << path << "': " << ec.message() << "\n";
        return true;
    }

    mod->print(out, nullptr);
    return false;
}

bool CodeGen::emit_object(llvm::StringRef path) {
    if (ensure_parent_dirs(path)) {
        return true;
    }
    llvm::SmallVector<llvm::SmallVector<char, 0>> objs{};
    if (emit_objects(objs)) {
        return true;
    }
    if (objs.size() == 1) {
        return write_file(path, objs.front());
    }
    // merge the parts into one relocatable object
    llvm::SmallVector<std::string> obj_paths{};
    const llvm::scope_exit remove_objs{[&] {
        for (const auto& p : obj_paths) {
            llvm::sys::fs::remove(p);
        }
    }};
    return write_temp_objects(objs, obj_paths) || link(obj_paths, path, true);
}

bool CodeGen::emit_archive(llvm::StringRef path) {
    llvm::SmallVector<llvm::SmallVector<char, 0>> objs{};
    if (emit_objects(objs)) {
        return true;
    }

    if (ensure_parent_dirs(path)) {
        return true;
    }

    llvm::SmallVector<std::string> member_names{};
    llvm::SmallVector<llvm::NewArchiveMember> members{};
    for (const auto& obj : objs) {
        member_names.push_back(input_derived_name(
            args.input_file_name, "",
            objs.size() == 1 ? ".o" : "." + std::to_string(member_names.size()) + ".o"));
        members.emplace_back(
            llvm::MemoryBufferRef{llvm::StringRef{obj.data(), obj.size()}, member_names.back()});
    }

    if (llvm::Error err = llvm::writeArchive(
            path, members, llvm::SymtabWritingMode::NormalSymtab,
            llvm::object::Archive::getDefaultKindForTriple(mod->getTargetTriple()), true, false)) {
        llvm::errs() << "error: could not write archive '" << path
                     << "': " << llvm::toString(std::move(err)) << "\n";
        return true;
    }
    return false;
}

bool CodeGen::emit_executable() {
    llvm::SmallVector<llvm::SmallVector<char, 0>> objs{};
    if (emit_objects(objs)) {
        return true;
    }
    llvm::SmallVector<std::string> obj_paths{};
    const llvm::scope_exit remove_objs{[&] {
        for (const auto& p : obj_paths) {
            llvm::sys::fs::remove(p);
        }
    }};
    const std::string_view exe_ext = mod->getTargetTriple().isOSWindows() ? ".exe" : "";
    return write_temp_objects(objs, obj_paths) || link(obj_paths, output_path("", exe_ext), false);
}

bool CodeGen::emit() {
    if (init_target()) {
        return true;
    }

    init_debug_info(*this);
    const hir::DiagnosticId hir_diags_end = ctx.diagnostics_end_id();
    lower_functions();
    ctx.print_diagnostics_from(hir_diags_end);
    if (lowering_failed) {
        return true;
    }
    finalize_debug_info(*this);

    if (llvm::verifyModule(*mod, &llvm::errs())) {
        return true;
    }

    optimize();

    const bool lib = args.flags[CLI_FLAG_LIB];
    bool failed{};
    if (args.flags[CLI_FLAG_EMIT_LLVM]) {
        failed = emit_llvm_ir(output_path("", ".ll"));
    } else if (args.flags[CLI_FLAG_EMIT_OBJ]) {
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
