//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "cli/args.h"
#include "compiler/codegen/llvm/c_abi.hpp"
#include "compiler/hir/context.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef BEARC_COMPILER_BACKENDS_LLVM_HPP
#define BEARC_COMPILER_BACKENDS_LLVM_HPP

namespace codegen {

struct Place {
    llvm::Value* addr;
    llvm::Type* type;
};

enum class rt_panic : uint8_t { msg, todo, bounds, slice, count };

using StrGlobalCache = llvm::DenseMap<hir::HirId, llvm::GlobalVariable*>;
using LocalSlotMap = llvm::DenseMap<hir::HirId, Place>;
using FunctionMap = llvm::DenseMap<hir::HirId, llvm::Function*>;
using ConstGlobalMap = llvm::DenseMap<hir::HirId, llvm::GlobalVariable*>;
using StaticGlobalMap = llvm::DenseMap<hir::HirId, llvm::GlobalVariable*>;

struct LoweredStruct {
    llvm::StructType* type;
    // each member's element, nullopt if it's zero-sized
    llvm::SmallVector<std::optional<unsigned>, 8> fields;
};

using StructTypeMap = llvm::DenseMap<hir::HirId, LoweredStruct>;
using StructLayoutMap = llvm::DenseMap<llvm::StructType*, hir::Layout>;

struct LoopTargets {
    hir::ExecId loop;
    llvm::BasicBlock* continue_bb;
    llvm::BasicBlock* break_bb;
};

struct MatchTargets {
    llvm::BasicBlock* end_bb;
    llvm::Type* result_ty; // null when the match yields no value
    llvm::SmallVector<std::pair<llvm::Value*, llvm::BasicBlock*>, 4> incoming;
};

struct DebugInfoState {
    std::unique_ptr<llvm::DIBuilder> builder;
    llvm::DICompileUnit* cu{};
    llvm::DenseMap<hir::HirId, llvm::DIFile*> files;
    llvm::DenseMap<hir::HirId, llvm::DIType*> types;
    llvm::DenseMap<hir::HirId, llvm::DICompositeType*> composites;
};

struct FnState {
    llvm::Function* fn{};
    llvm::BasicBlock* trap_bb{};
    llvm::Value* sret{};
    std::optional<CAbiValue> c_ret;
    LocalSlotMap local_slots;
    llvm::SmallVector<LoopTargets> loops;
    llvm::SmallVector<MatchTargets*> matches;
    llvm::SmallVector<llvm::DIScope*> di_scopes;
    bool is_entry_main{};

    void reset(llvm::Function* new_fn, bool new_is_entry_main, unsigned slot_cnt) {
        fn = new_fn;
        trap_bb = nullptr;
        sret = nullptr;
        c_ret = std::nullopt;
        is_entry_main = new_is_entry_main;
        local_slots.clear();
        local_slots.reserve(slot_cnt);
        loops.clear();
        matches.clear();
        di_scopes.clear();
    }
};

class CodeGen {
    hir::Context& ctx;
    const bearc_args_t& args;
    llvm::LLVMContext llvm_ctx;
    std::unique_ptr<llvm::Module> mod;
    llvm::IRBuilder<> builder;
    StrGlobalCache str_globals;
    FunctionMap functions;
    std::vector<hir::DefId> functions_to_lower;
    ConstGlobalMap const_globals;
    StaticGlobalMap static_globals;
    StructTypeMap struct_types;
    StructLayoutMap struct_layouts;
    const llvm::Target* target{};
    std::unique_ptr<llvm::TargetMachine> target_machine;
    FnState fn_state;
    DebugInfoState debug_info;
    std::array<llvm::Function*, std::to_underlying(rt_panic::count)> panic_fns{};
    bool lowering_failed{};

    llvm::Function* panic_fn(rt_panic kind, llvm::ArrayRef<llvm::Value*> args);

    void report_unsupported_at(hir::Span span, std::string_view what);
    bool init_target();
    [[nodiscard]] std::unique_ptr<llvm::TargetMachine> make_target_machine() const;
    void optimize();
    void lower_functions();
    std::string output_path(std::string_view default_prefix, std::string_view default_ext) const;
    bool emit_llvm_ir(llvm::StringRef path);
    bool emit_objects(llvm::SmallVectorImpl<llvm::SmallVector<char, 0>>& objs);
    bool emit_object(llvm::StringRef path);
    bool emit_archive(llvm::StringRef path);
    bool emit_executable();
    bool link(llvm::ArrayRef<std::string> obj_paths, llvm::StringRef out_path,
              bool relocatable) const;

  public:
    CodeGen(hir::Context& ctx, const bearc_args_t& args);
    CodeGen(const CodeGen&) = delete;
    auto& operator=(const CodeGen&) = delete;
    // emit ouput files for this CodeGen (based on the hir::Context from which this CodeGen was
    // created)
    // - returns true on failure, else false
    bool emit();

    [[nodiscard]] const bearc_args_t& get_args() const { return args; }

    [[nodiscard]] llvm::IntegerType* usize_type() {
        return llvm::Type::getIntNTy(llvm_ctx, ctx.register_size_bytes() * 8);
    }

    [[nodiscard]] llvm::StructType* fat_ptr_type() {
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

    [[nodiscard]] llvm::StringRef symbol_ref(hir::SymbolId sid) const {
        const std::string_view sv = ctx.symbol(sid);
        return llvm::StringRef{sv.data(), sv.size()};
    }

    [[nodiscard]] llvm::IRBuilder<>& get_builder() { return builder; }

    [[nodiscard]] FnState& get_fn_state() { return fn_state; }

    [[nodiscard]] FunctionMap& get_functions() { return functions; }

    void queue_function(hir::DefId did) { functions_to_lower.push_back(did); }

    [[nodiscard]] ConstGlobalMap& get_const_globals() { return const_globals; }

    [[nodiscard]] StaticGlobalMap& get_static_globals() { return static_globals; }

    [[nodiscard]] StructTypeMap& get_struct_types() { return struct_types; }

    /// the hir's layouts of structs, unions, and variants
    [[nodiscard]] StructLayoutMap& get_struct_layouts() { return struct_layouts; }

    [[nodiscard]] DebugInfoState& get_debug_info() { return debug_info; }

    [[nodiscard]] bool emitting_debug_info() const { return debug_info.builder != nullptr; }

    [[nodiscard]] bool building_lib() const { return args.flags[CLI_FLAG_LIB]; }

    /// the output gets linked with other objects, so its symbols matter outside of it
    [[nodiscard]] bool building_for_linking() const {
        return building_lib() || args.flags[CLI_FLAG_EMIT_OBJ] || args.link_arg_cnt != 0;
    }

    void report_unsupported(hir::ExecId eid, std::string_view what);

    void report_unsupported_def(hir::DefId did, std::string_view what);

    [[nodiscard]] bool failed() const { return lowering_failed; }

    [[nodiscard]] llvm::FunctionCallee memcmp_fn();

    void emit_trap_if(llvm::Value* cond);

    void emit_panic(rt_panic kind, llvm::ArrayRef<llvm::Value*> args, hir::Span span);

    void emit_panic_if(llvm::Value* cond, rt_panic kind, llvm::ArrayRef<llvm::Value*> args,
                       hir::Span span);
};

} // namespace codegen

#endif
