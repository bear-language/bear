//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_CODEGEN_LLVM_EXEC_HPP
#define BEARC_COMPILER_CODEGEN_LLVM_EXEC_HPP

#include "compiler/codegen/llvm/codegen.hpp"

namespace codegen {

/// only declares functions that are kept even if unused
void declare_root_function(CodeGen& cg, hir::DefId did, bool is_entry_main);

void lower_exported_globals(CodeGen& cg);

void lower_function(CodeGen& cg, hir::DefId did, bool is_entry_main);

void lower_entry_wrapper(CodeGen& cg, hir::DefId main_did);

} // namespace codegen

#endif
