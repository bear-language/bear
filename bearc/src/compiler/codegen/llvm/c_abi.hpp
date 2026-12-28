//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_CODEGEN_LLVM_C_ABI_HPP
#define BEARC_COMPILER_CODEGEN_LLVM_C_ABI_HPP

#include "compiler/hir/indexing.hpp"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Alignment.h"
#include <optional>

namespace codegen {

class CodeGen;

struct CAbiValue {
    enum class pass : uint8_t {
        direct,   // as `coerced`
        indirect, // `sret` or `byval`
        ignore,
    };
    pass how = pass::ignore;
    llvm::Type* type{}; // null if void
    llvm::Type* coerced{};
    uint64_t offset{}; // of `coerced` within `type`

    /// with byte offsets within `type`
    [[nodiscard]] llvm::SmallVector<std::pair<llvm::Type*, uint64_t>, 2>
    parts(const llvm::DataLayout& dl) const;
};

struct CSignature {
    llvm::FunctionType* fn_ty{};
    llvm::AttributeList attrs;
    CAbiValue ret;
    llvm::SmallVector<CAbiValue, 8> params;
    bool has_aggregate{};
};

[[nodiscard]] bool is_c_function(CodeGen& cg, hir::DefId did);

/// the symbol that C headers give an extern function
[[nodiscard]] std::string c_symbol_name(CodeGen& cg, llvm::StringRef name);

/// - none if the target or one of the types isn't supported
[[nodiscard]] std::optional<CSignature>
c_signature_for(CodeGen& cg, hir::DefId did, llvm::ArrayRef<hir::TypeId> variadic_args = {});

void load_c_parts(CodeGen& cg, const CAbiValue& value, llvm::Value* addr,
                  llvm::SmallVectorImpl<llvm::Value*>& out);

void store_c_parts(CodeGen& cg, const CAbiValue& value, llvm::ArrayRef<llvm::Value*> parts,
                   llvm::Value* addr);

} // namespace codegen

#endif
