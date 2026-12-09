//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_CODEGEN_LLVM_DEBUG_INFO_HPP
#define BEARC_COMPILER_CODEGEN_LLVM_DEBUG_INFO_HPP

#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/hir/span.hpp"

namespace codegen {

void init_debug_info(CodeGen& cg);

void finalize_debug_info(CodeGen& cg);

void begin_fn_debug_info(CodeGen& cg, hir::DefId did, llvm::Function* fn);

void declare_param_debug_info(CodeGen& cg, hir::DefId param_did, uint32_t arg_no,
                              llvm::AllocaInst* slot);

void declare_global_debug_info(CodeGen& cg, hir::DefId did, llvm::GlobalVariable* global);

void push_debug_scope(CodeGen& cg, hir::Span span, hir::IdSlice<hir::DefId> defs);

void pop_debug_scope(CodeGen& cg);

void set_debug_loc(CodeGen& cg, hir::Span span);

} // namespace codegen

#endif
