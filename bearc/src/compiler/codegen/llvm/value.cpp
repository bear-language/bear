//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/ADT/APFloat.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalValue.h"
#include <cstdint>
#include <string_view>
#include <utility>

namespace codegen {

using hir::builtin_type;

llvm::Type* lower_builtin_type(CodeGen& cg, builtin_type type) {
    auto& llvm_ctx = cg.get_llvm_context();
    switch (type) {
    case builtin_type::u8:
    case builtin_type::i8:
    case builtin_type::charr:
        return llvm::Type::getInt8Ty(llvm_ctx);
    case builtin_type::u16:
    case builtin_type::i16:
        return llvm::Type::getInt16Ty(llvm_ctx);
    case builtin_type::u32:
    case builtin_type::i32:
        return llvm::Type::getInt32Ty(llvm_ctx);
    case builtin_type::u64:
    case builtin_type::i64:
        return llvm::Type::getInt64Ty(llvm_ctx);
    case builtin_type::f32:
        return llvm::Type::getFloatTy(llvm_ctx);
    case builtin_type::f64:
        return llvm::Type::getDoubleTy(llvm_ctx);
    case builtin_type::voidd:
        return llvm::Type::getInt8Ty(llvm_ctx);
    case builtin_type::str:
        return cg.fat_ptr_type();
    case builtin_type::nullpointer:
        return llvm::PointerType::getUnqual(llvm_ctx);
    case builtin_type::boolean:
        return llvm::Type::getInt1Ty(llvm_ctx);
    }
    std::unreachable();
}

hir::TypeId strip_deftypes(CodeGen& cg, hir::TypeId tid) {
    const hir::Context& ctx = cg.get_hir_context();
    while (ctx.type(tid).holds<hir::TypeDeftype>()) {
        tid = ctx.type(tid).as<hir::TypeDeftype>().true_type;
    }
    return tid;
}

std::optional<builtin_type> builtin_of(CodeGen& cg, hir::TypeId tid) {
    const hir::Type* type = &cg.get_hir_context().type(strip_deftypes(cg, tid));
    if (type->holds<hir::TypeBuiltin>()) {
        return type->as<hir::TypeBuiltin>().type;
    }
    return std::nullopt;
}

llvm::Type* lower_type(CodeGen& cg, hir::TypeId tid) {
    const hir::Type& type = cg.get_hir_context().type(strip_deftypes(cg, tid));
    if (type.holds<hir::TypeBuiltin>()) {
        return lower_builtin_type(cg, type.as<hir::TypeBuiltin>().type);
    }
    if (type.holds<hir::TypePtr>() || type.holds<hir::TypeRef>() || type.holds<hir::TypeFnPtr>()) {
        return llvm::PointerType::getUnqual(cg.get_llvm_context());
    }
    if (type.holds<hir::TypeSlice>()) {
        return cg.fat_ptr_type();
    }
    if (type.holds<hir::TypeArr>()) {
        llvm::Type* inner = lower_type(cg, type.as<hir::TypeArr>().inner);
        return inner && !inner->isVoidTy()
                   ? llvm::ArrayType::get(inner, type.as<hir::TypeArr>().canonical_size)
                   : nullptr;
    }
    if (type.holds<hir::TypeStruct>()) {
        const LoweredStruct* lowered = lower_struct(cg, tid);
        return lowered ? lowered->type : nullptr;
    }
    if (type.holds<hir::TypeUnion>()) {
        return lower_union(cg, tid);
    }
    if (type.holds<hir::TypeVariant>()) {
        return lower_variant(cg, strip_deftypes(cg, tid));
    }
    return nullptr;
}

llvm::Align storage_align(CodeGen& cg, llvm::Type* ty) {
    const llvm::Align align = cg.get_llvm_mod().getDataLayout().getPrefTypeAlign(ty);
    while (ty->isArrayTy()) {
        ty = ty->getArrayElementType();
    }
    const auto& layouts = cg.get_struct_layouts();
    const auto it = layouts.find(llvm::dyn_cast<llvm::StructType>(ty));
    return it == layouts.end() ? align : std::max(align, llvm::Align{it->second.alignment});
}

bool is_empty_type(CodeGen& cg, llvm::Type* ty) {
    const auto& layouts = cg.get_struct_layouts();
    const auto it = layouts.find(llvm::dyn_cast<llvm::StructType>(ty));
    return it != layouts.end() && it->second.empty;
}

llvm::StructType* lower_variant(CodeGen& cg, hir::TypeId tid) {
    hir::Context& ctx = cg.get_hir_context();
    const hir::DefId did = ctx.type(tid).as<hir::TypeVariant>().def_id;
    StructTypeMap& structs = cg.get_struct_types();
    if (const auto it = structs.find(did.raw()); it != structs.end()) {
        return it->second.type;
    }
    const hir::Layout layout = ctx.layout_for_type(tid);
    const auto offsets = ctx.offset_slice(ctx.offset_slice_for_def(did).as_id());
    const uint64_t discrim_offset = ctx.offset(offsets.get(1)).raw();
    // the payload is an array of the most aligned member's alignment if possible, else of bytes
    uint64_t payload_align = 1;
    for (const auto fidx : ctx.ordered_defs_for(did)) {
        for (const auto midx : ctx.def(fidx).as<hir::DefVariantField>().members) {
            const hir::Def& member = ctx.def(midx);
            const hir::TypeId member_tid = member.as<hir::DefVariable>().type_id;
            llvm::Type* member_ty = lower_type(cg, member_tid);
            if (!member_ty || member_ty->isVoidTy()) {
                return nullptr;
            }
            payload_align
                = std::max<uint64_t>({payload_align, ctx.layout_for_type(member_tid).alignment,
                                      member.alignment_preference});
        }
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    llvm::Type* byte = llvm::Type::getInt8Ty(cg.get_llvm_context());
    llvm::Type* unit = llvm::Type::getIntNTy(cg.get_llvm_context(), payload_align * 8);
    if (dl.getABITypeAlign(unit).value() != payload_align || discrim_offset % payload_align) {
        unit = byte;
    }
    llvm::Type* discrim_ty
        = lower_builtin_type(cg, ctx.def(did).as<hir::DefVariant>().type_of_discriminant());
    llvm::SmallVector<llvm::Type*, 3> elems{
        llvm::ArrayType::get(unit, discrim_offset / dl.getTypeAllocSize(unit)), discrim_ty};
    // measure a literal struct
    if (dl.getTypeAllocSize(llvm::StructType::get(cg.get_llvm_context(), elems)) != layout.width) {
        elems.push_back(llvm::ArrayType::get(byte, layout.width - discrim_offset
                                                       - dl.getTypeAllocSize(discrim_ty)));
    }
    const std::string_view name = ctx.symbol(ctx.def(did).name);
    llvm::StructType* variant_ty = llvm::StructType::create(
        cg.get_llvm_context(), elems, llvm::StringRef{name.data(), name.size()});
    structs[did.raw()] = LoweredStruct{.type = variant_ty, .fields = {}};
    cg.get_struct_layouts()[variant_ty] = layout;
    return variant_ty;
}

llvm::StructType* lower_union(CodeGen& cg, hir::TypeId tid) {
    hir::Context& ctx = cg.get_hir_context();
    const hir::DefId did = ctx.type(tid).as<hir::TypeUnion>().def_id;
    StructTypeMap& structs = cg.get_struct_types();
    if (const auto it = structs.find(did.raw()); it != structs.end()) {
        return it->second.type;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    llvm::Type* widest = nullptr;
    for (const auto didx : ctx.ordered_defs_for(did)) {
        const auto maybe_var = ctx.def(didx).try_as<hir::DefVariable>();
        if (!maybe_var) {
            continue;
        }
        llvm::Type* member_ty = lower_type(cg, maybe_var.value().type_id);
        if (!member_ty || member_ty->isVoidTy()) {
            return nullptr;
        }
        if (!widest || dl.getABITypeAlign(member_ty) > dl.getABITypeAlign(widest)
            || (dl.getABITypeAlign(member_ty) == dl.getABITypeAlign(widest)
                && dl.getTypeAllocSize(member_ty) > dl.getTypeAllocSize(widest))) {
            widest = member_ty;
        }
    }
    llvm::SmallVector<llvm::Type*, 2> elems;
    if (widest) {
        elems.push_back(widest);
    }
    const hir::Layout layout = ctx.layout_for_type(tid);
    const uint64_t size = widest ? dl.getTypeAllocSize(widest).getFixedValue() : 0;
    if (layout.width > size) {
        elems.push_back(llvm::ArrayType::get(llvm::Type::getInt8Ty(cg.get_llvm_context()),
                                             layout.width - size));
    }
    const std::string_view name = ctx.symbol(ctx.def(did).name);
    llvm::StructType* union_ty = llvm::StructType::create(
        cg.get_llvm_context(), elems, llvm::StringRef{name.data(), name.size()});
    structs[did.raw()] = LoweredStruct{.type = union_ty, .fields = {}};
    cg.get_struct_layouts()[union_ty] = layout;
    return union_ty;
}

const LoweredStruct* lower_struct(CodeGen& cg, hir::TypeId tid) {
    hir::Context& ctx = cg.get_hir_context();
    const hir::TypeStruct struct_ty = ctx.type(tid).as<hir::TypeStruct>();
    StructTypeMap& structs = cg.get_struct_types();
    if (const auto it = structs.find(struct_ty.def_id.raw()); it != structs.end()) {
        return &it->second;
    }
    const hir::Layout layout = ctx.layout_for_type(tid);
    const auto offsets = ctx.offset_slice(ctx.offset_slice_for_type(tid).as_id());
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    llvm::Type* byte = llvm::Type::getInt8Ty(cg.get_llvm_context());

    LoweredStruct lowered{};
    llvm::SmallVector<llvm::Type*, 8> elems;
    uint64_t end = 0;
    const auto pad_to = [&](uint64_t offset) {
        elems.push_back(llvm::ArrayType::get(byte, offset - end));
        end = offset;
    };
    const auto members = ctx.ordered_defs_for(struct_ty.def_id);
    for (hir::HirSize i = 0; i < members.len(); ++i) {
        const hir::Def& member = ctx.def(members.get(i));
        const auto maybe_var = member.try_as<hir::DefVariable>();
        llvm::Type* member_ty = maybe_var ? lower_type(cg, maybe_var.value().type_id) : nullptr;
        if (!member_ty || member_ty->isVoidTy()) {
            return nullptr;
        }
        if (member.maybe_zero_sized && is_empty_type(cg, member_ty)) {
            lowered.fields.push_back(std::nullopt);
            continue;
        }
        const uint64_t offset = ctx.offset(offsets.get(i)).raw();
        if (llvm::alignTo(end, dl.getABITypeAlign(member_ty)) != offset) {
            pad_to(offset);
        }
        lowered.fields.push_back(elems.size());
        elems.push_back(member_ty);
        end = offset + dl.getTypeAllocSize(member_ty);
    }
    const std::string_view name
        = struct_ty.anonymous ? "anon" : ctx.symbol(ctx.def(struct_ty.def_id).name);
    // measure a literal struct: the DataLayout caches layouts, so a named type must not be
    // measured before its body is final
    if (dl.getTypeAllocSize(llvm::StructType::get(cg.get_llvm_context(), elems)) != layout.width) {
        pad_to(layout.width);
    }
    lowered.type = llvm::StructType::create(cg.get_llvm_context(), elems,
                                            llvm::StringRef{name.data(), name.size()});
    cg.get_struct_layouts()[lowered.type] = layout;
    return &(structs[struct_ty.def_id.raw()] = std::move(lowered));
}

llvm::FunctionType* lower_fn_type(CodeGen& cg, hir::IdSlice<hir::TypeId> param_types,
                                  hir::OptId<hir::TypeId> return_type,
                                  llvm::SmallVectorImpl<llvm::Type*>& param_tys,
                                  llvm::Type* default_ret_ty, bool variadic) {
    const hir::Context& ctx = cg.get_hir_context();
    param_tys.clear();
    for (const auto tidx : param_types) {
        llvm::Type* ty = lower_type(cg, ctx.type_id(tidx));
        if (!ty || ty->isVoidTy()) {
            return nullptr;
        }
        param_tys.push_back(is_mem_type(ty) ? llvm::PointerType::getUnqual(cg.get_llvm_context())
                                            : ty);
    }
    llvm::Type* ret_ty
        = return_type.has_value() ? lower_type(cg, return_type.as_id()) : default_ret_ty;
    if (!ret_ty) {
        return nullptr;
    }
    if (is_mem_type(ret_ty)) {
        param_tys.insert(param_tys.begin(), llvm::PointerType::getUnqual(cg.get_llvm_context()));
        ret_ty = llvm::Type::getVoidTy(cg.get_llvm_context());
    }
    return llvm::FunctionType::get(ret_ty, param_tys, variadic);
}

llvm::Constant* lower_compt_constant(CodeGen& cg, const hir::ExecComptConstant constant) {
    auto& mod = cg.get_llvm_mod();
    llvm::LLVMContext& lctx = mod.getContext();

    switch (constant.type_builtin()) {
    case builtin_type::u8:
        return int_constant(lctx, 8, constant.as<uint8_t>());
    case builtin_type::i8:
        return int_constant(lctx, 8, constant.as<int8_t>());
    case builtin_type::u16:
        return int_constant(lctx, 16, constant.as<uint16_t>());
    case builtin_type::i16:
        return int_constant(lctx, 16, constant.as<int16_t>());
    case builtin_type::u32:
        return int_constant(lctx, 32, constant.as<uint32_t>());
    case builtin_type::i32:
        return int_constant(lctx, 32, constant.as<int32_t>());
    case builtin_type::u64:
        return int_constant(lctx, 64, constant.as<uint64_t>());
    case builtin_type::i64:
        return int_constant(lctx, 64, constant.as<int64_t>());
    case builtin_type::charr:
        return int_constant(lctx, 8, static_cast<uint8_t>(constant.as<char>()));
    case builtin_type::f32:
        return llvm::ConstantFP::get(lctx, llvm::APFloat{constant.as<float>()});
    case builtin_type::f64:
        return llvm::ConstantFP::get(lctx, llvm::APFloat{constant.as<double>()});
    case builtin_type::str: {
        const hir::SymbolId sid = constant.as<hir::SymbolId>();
        llvm::GlobalVariable* global = cg.str_global_for(sid);
        llvm::IntegerType* len_type = cg.usize_type();
        return llvm::ConstantStruct::get(
            cg.fat_ptr_type(),
            {global, llvm::ConstantInt::get(len_type, cg.get_hir_context().symbol(sid).size())});
    }
    case builtin_type::nullpointer:
        return llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(lctx));
    case builtin_type::boolean:
        return llvm::ConstantInt::getBool(lctx, constant.as<bool>());
    case builtin_type::voidd:
        return llvm::ConstantInt::get(llvm::Type::getInt8Ty(lctx), 0);
    }
    std::unreachable();
}

} // namespace codegen
