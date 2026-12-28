//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/split.hpp"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <optional>
#include <utility>

namespace codegen {

namespace {

using PartMap = llvm::DenseMap<const llvm::GlobalValue*, unsigned>;

bool is_copyable(const llvm::GlobalVariable& global) {
    return global.hasLocalLinkage() && global.isConstant() && global.hasGlobalUnnamedAddr();
}

/// whether `pred` holds for any part using `gv`
bool any_part_using(const llvm::GlobalValue& gv, const PartMap& parts,
                    llvm::function_ref<bool(unsigned)> pred) {
    llvm::SmallVector<const llvm::User*> stack{gv.users()};
    llvm::SmallPtrSet<const llvm::User*, 8> seen;
    while (!stack.empty()) {
        const llvm::User* user = stack.pop_back_val();
        if (!seen.insert(user).second) {
            continue;
        }
        const auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
        const auto* owner = inst ? inst->getFunction() : llvm::dyn_cast<llvm::GlobalValue>(user);
        const auto it = owner ? parts.find(owner) : parts.end();
        if (it == parts.end()) {
            stack.append(user->user_begin(), user->user_end());
        } else if (pred(it->second)) {
            return true;
        }
    }
    return false;
}

void make_hidden_symbol(llvm::GlobalValue& gv, llvm::StringRef suffix) {
    gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
    gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
    if (suffix.empty() && gv.hasName()) {
        return;
    }
    gv.setName((gv.hasName() ? gv.getName() : "unnamed") + suffix);
    const auto* fn = llvm::dyn_cast<llvm::Function>(&gv);
    if (llvm::DISubprogram* sp = fn ? fn->getSubprogram() : nullptr;
        sp && !sp->getLinkageName().empty()) {
        sp->replaceLinkageName(llvm::MDString::get(gv.getContext(), gv.getName()));
    }
}

void report_load_error(llvm::Error err) {
    llvm::errs() << "error: could not load part of the module: " << llvm::toString(std::move(err))
                 << "\n";
}

} // namespace

ModuleSplit split_module(llvm::Module& mod, unsigned part_cnt, llvm::StringRef local_suffix) {
    PartMap parts;
    uint64_t inst_cnt = 0;
    for (const llvm::Function& fn : mod) {
        inst_cnt += fn.getInstructionCount();
    }
    uint64_t insts_before = 0;
    for (const llvm::Function& fn : mod) {
        if (!fn.isDeclaration()) {
            parts[&fn] = insts_before * part_cnt / inst_cnt;
            insts_before += fn.getInstructionCount();
        }
    }
    for (const llvm::GlobalVariable& global : mod.globals()) {
        if (global.isDeclaration() || is_copyable(global)) {
            continue;
        }
        unsigned part = 0;
        any_part_using(global, parts, [&part](unsigned user_part) {
            part = user_part;
            return true;
        });
        parts[&global] = part;
    }

    for (llvm::GlobalValue& gv : mod.global_values()) {
        const auto it = parts.find(&gv);
        if (it != parts.end() && gv.hasLocalLinkage()
            && any_part_using(gv, parts, [&it](unsigned part) { return part != it->second; })) {
            make_hidden_symbol(gv, local_suffix);
        }
    }

    ModuleSplit split;
    for (const llvm::Function& fn : mod) {
        split.functions.push_back(parts.lookup(&fn));
    }
    for (const llvm::GlobalVariable& global : mod.globals()) {
        split.globals.push_back(is_copyable(global) ? std::nullopt
                                                    : std::optional{parts.lookup(&global)});
    }
    return split;
}

std::unique_ptr<llvm::Module> load_part(llvm::MemoryBufferRef bitcode, llvm::LLVMContext& llvm_ctx,
                                        const ModuleSplit& split, unsigned part) {
    auto maybe_mod = llvm::getLazyBitcodeModule(bitcode, llvm_ctx);
    if (!maybe_mod) {
        report_load_error(maybe_mod.takeError());
        return nullptr;
    }
    std::unique_ptr<llvm::Module> mod = std::move(*maybe_mod);

    for (auto [fn, fn_part] : llvm::zip(mod->functions(), split.functions)) {
        if (fn_part != part && !fn.isDeclaration()) {
            fn.deleteBody();
            fn.setComdat(nullptr);
        }
    }
    llvm::SmallVector<llvm::GlobalVariable*> copies;
    for (auto [global, global_part] : llvm::zip(mod->globals(), split.globals)) {
        if (!global_part.has_value()) {
            copies.push_back(&global);
        } else if (global_part.value() != part && !global.isDeclaration()) {
            global.setInitializer(nullptr);
            global.setLinkage(llvm::GlobalValue::ExternalLinkage);
            global.setComdat(nullptr);
            global.clearMetadata();
        }
    }
    if (llvm::Error err = mod->materializeAll()) {
        report_load_error(std::move(err));
        return nullptr;
    }
    // in reverse, since initializers only use earlier globals
    for (llvm::GlobalVariable* copy : llvm::reverse(copies)) {
        copy->removeDeadConstantUsers();
        if (copy->use_empty()) {
            copy->eraseFromParent();
        }
    }
    return mod;
}

} // namespace codegen
