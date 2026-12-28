//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef CLI_TARGET_H

#define CLI_TARGET_H

#include "cli/args.h"
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

bool is_known_target(const char* triple);

#ifdef __cplusplus
} // extern "C"

#include "llvm/TargetParser/Triple.h"

/// the host's, unless `--target` was given
llvm::Triple target_triple(const bearc_args_t& args);

/// whether the host's C compiler targets something else
bool is_cross_target(const llvm::Triple& target);
#endif

#endif // !CLI_TARGET_H
