//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "cli/target.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/TargetParser/Host.h"

extern "C" bool is_known_target(const char* triple) {
    const llvm::Triple parsed{llvm::Triple::normalize(triple)};
    if (parsed.getArch() == llvm::Triple::UnknownArch) {
        return false;
    }
    const unsigned ptr_size = llvm::DataLayout{parsed.computeDataLayout()}.getPointerSize();
    return ptr_size == 4 || ptr_size == 8;
}

llvm::Triple target_triple(const bearc_args_t& args) {
    return llvm::Triple{args.target ? llvm::Triple::normalize(args.target)
                                    : llvm::sys::getDefaultTargetTriple()};
}

bool is_cross_target(const llvm::Triple& target) {
    const llvm::Triple host{llvm::sys::getDefaultTargetTriple()};
    if (target.isMacOSX() && host.isMacOSX()) {
        return target.getArch() != host.getArch();
    }
    return target.getArch() != host.getArch() || target.getOS() != host.getOS()
           || target.getEnvironment() != host.getEnvironment();
}
