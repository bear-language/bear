//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/debug_info.hpp"
#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Module.h"
#include <cstdint>
#include <filesystem>

namespace codegen {

using namespace hir;

namespace {

uint32_t dwarf_line(Span span) { return span.is_generated() ? 0 : span.line + 1; }

uint32_t dwarf_col(Span span) { return span.is_generated() ? 0 : span.col + 1; }

llvm::DIFile* di_file_for(CodeGen& cg, FileId fid) {
    DebugInfoState& di = cg.get_debug_info();
    auto [it, inserted] = di.files.try_emplace(fid.raw(), nullptr);
    if (!inserted) {
        return it->second;
    }
    std::filesystem::path path{cg.get_hir_context().file_name(fid)};
    std::error_code ec;
    if (const auto absolute = std::filesystem::absolute(path, ec); !ec) {
        path = absolute;
    }
    it->second = di.builder->createFile(path.filename().string(), path.parent_path().string());
    return it->second;
}

llvm::DIFile* di_file_for_span(CodeGen& cg, Span span) {
    return span.is_generated() ? nullptr : di_file_for(cg, span.file_id);
}

/// debuggers show a top-level name without its leading `..`
llvm::StringRef without_root(llvm::StringRef symbol) {
    symbol.consume_front("..");
    return symbol;
}

uint64_t size_in_bits(CodeGen& cg, llvm::Type* ty) {
    return cg.get_llvm_mod().getDataLayout().getTypeAllocSizeInBits(ty);
}

llvm::DIType* di_fat_ptr_type(CodeGen& cg, llvm::StringRef name, llvm::DIType* elem) {
    DebugInfoState& di = cg.get_debug_info();
    llvm::StructType* fat_ty = cg.fat_ptr_type();
    const llvm::StructLayout* layout = cg.get_llvm_mod().getDataLayout().getStructLayout(fat_ty);
    const uint64_t ptr_bits = size_in_bits(cg, fat_ty->getElementType(0));
    const uint64_t len_bits = size_in_bits(cg, fat_ty->getElementType(1));

    llvm::DICompositeType* di_fat
        = di.builder->createStructType(di.cu, name, nullptr, 0, layout->getSizeInBits(), 0,
                                       llvm::DINode::FlagZero, nullptr, nullptr);
    llvm::Metadata* members[] = {
        di.builder->createMemberType(di_fat, "ptr", nullptr, 0, ptr_bits, 0,
                                     layout->getElementOffsetInBits(0), llvm::DINode::FlagZero,
                                     di.builder->createPointerType(elem, ptr_bits)),
        di.builder->createMemberType(
            di_fat, "len", nullptr, 0, len_bits, 0, layout->getElementOffsetInBits(1),
            llvm::DINode::FlagZero,
            di.builder->createBasicType("usize", len_bits, llvm::dwarf::DW_ATE_unsigned)),
    };
    di.builder->replaceArrays(di_fat, di.builder->getOrCreateArray(members));
    return di_fat;
}

llvm::DIType* di_builtin_type(CodeGen& cg, builtin_type bt) {
    DebugInfoState& di = cg.get_debug_info();
    uint32_t encoding = 0;
    switch (bt) {
    case builtin_type::u8:
    case builtin_type::u16:
    case builtin_type::u32:
    case builtin_type::u64:
        encoding = llvm::dwarf::DW_ATE_unsigned;
        break;
    case builtin_type::i8:
    case builtin_type::i16:
    case builtin_type::i32:
    case builtin_type::i64:
        encoding = llvm::dwarf::DW_ATE_signed;
        break;
    case builtin_type::f32:
    case builtin_type::f64:
        encoding = llvm::dwarf::DW_ATE_float;
        break;
    case builtin_type::boolean:
        encoding = llvm::dwarf::DW_ATE_boolean;
        break;
    case builtin_type::str:
        return di_fat_ptr_type(cg, "str",
                               cg.get_debug_info().builder->createBasicType(
                                   "u8", 8, llvm::dwarf::DW_ATE_unsigned_char));
    case builtin_type::nullpointer:
        return di.builder->createNullPtrType();
    case builtin_type::voidd:
        return nullptr;
    }
    return di.builder->createBasicType(builtin_type_to_cstr(bt),
                                       size_in_bits(cg, lower_builtin_type(cg, bt)), encoding);
}

llvm::DIType* di_type_for(CodeGen& cg, TypeId tid);

llvm::DISubroutineType* di_subroutine_type(CodeGen& cg, IdSlice<TypeId> param_types,
                                           OptId<TypeId> return_type) {
    Context& ctx = cg.get_hir_context();
    llvm::SmallVector<llvm::Metadata*, 8> signature;
    signature.push_back(return_type.has_value() ? di_type_for(cg, return_type.as_id()) : nullptr);
    for (const auto tidx : param_types) {
        signature.push_back(di_type_for(cg, ctx.type_id(tidx)));
    }
    DebugInfoState& di = cg.get_debug_info();
    return di.builder->createSubroutineType(di.builder->getOrCreateTypeArray(signature));
}

llvm::DIType* di_struct_type(CodeGen& cg, TypeId tid) {
    DebugInfoState& di = cg.get_debug_info();
    Context& ctx = cg.get_hir_context();
    const DefId did = ctx.type(tid).as<TypeStruct>().def_id;
    if (const auto it = di.composites.find(did.raw()); it != di.composites.end()) {
        return it->second;
    }
    const LoweredStruct* lowered = lower_struct(cg, tid);
    if (!lowered) {
        return nullptr;
    }
    llvm::StructType* struct_ty = lowered->type;
    const auto fields = lowered->fields;
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::StructLayout* layout = dl.getStructLayout(struct_ty);
    const Def& def = ctx.def(did);
    llvm::DICompositeType* di_struct = di.builder->createStructType(
        di.cu, struct_ty->getName(), di_file_for_span(cg, def.span), dwarf_line(def.span),
        layout->getSizeInBits(), ctx.layout_for_type(tid).alignment * 8, llvm::DINode::FlagZero,
        nullptr, nullptr);
    di.composites[did.raw()] = di_struct;
    llvm::SmallVector<llvm::Metadata*, 8> members;
    const auto member_dids = ctx.ordered_defs_for(did);
    for (HirSize i = 0; i < member_dids.len(); ++i) {
        const Def& member = ctx.def(member_dids.get(i));
        members.push_back(di.builder->createMemberType(
            di_struct, cg.symbol_ref(member.name), di_file_for_span(cg, member.span),
            dwarf_line(member.span),
            fields[i] ? size_in_bits(cg, struct_ty->getElementType(*fields[i])) : 0, 0,
            fields[i] ? layout->getElementOffsetInBits(*fields[i]).getFixedValue() : 0,
            llvm::DINode::FlagZero, di_type_for(cg, member.as<DefVariable>().type_id)));
    }
    di.builder->replaceArrays(di_struct, di.builder->getOrCreateArray(members));
    return di_struct;
}

llvm::DIType* di_union_type(CodeGen& cg, TypeId tid) {
    DebugInfoState& di = cg.get_debug_info();
    Context& ctx = cg.get_hir_context();
    const DefId did = ctx.type(tid).as<TypeUnion>().def_id;
    if (const auto it = di.composites.find(did.raw()); it != di.composites.end()) {
        return it->second;
    }
    llvm::StructType* union_ty = lower_union(cg, tid);
    if (!union_ty) {
        return nullptr;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const Def& def = ctx.def(did);
    llvm::DICompositeType* di_union = di.builder->createUnionType(
        di.cu, union_ty->getName(), di_file_for_span(cg, def.span), dwarf_line(def.span),
        size_in_bits(cg, union_ty), ctx.layout_for_type(tid).alignment * 8, llvm::DINode::FlagZero,
        nullptr);
    di.composites[did.raw()] = di_union;
    llvm::SmallVector<llvm::Metadata*, 8> members;
    for (const auto didx : ctx.ordered_defs_for(did)) {
        const Def& member = ctx.def(didx);
        if (!member.holds<DefVariable>()) {
            continue;
        }
        const TypeId member_tid = member.as<DefVariable>().type_id;
        members.push_back(di.builder->createMemberType(
            di_union, cg.symbol_ref(member.name), di_file_for_span(cg, member.span),
            dwarf_line(member.span), size_in_bits(cg, lower_type(cg, member_tid)), 0, 0,
            llvm::DINode::FlagZero, di_type_for(cg, member_tid)));
    }
    di.builder->replaceArrays(di_union, di.builder->getOrCreateArray(members));
    return di_union;
}

// laid out like rust's enums, which debuggers understand:
// struct { variant_part(discriminant) { variant(0): Field0 { members... }, ... } }
llvm::DIType* di_variant_type(CodeGen& cg, TypeId tid) {
    DebugInfoState& di = cg.get_debug_info();
    Context& ctx = cg.get_hir_context();
    const DefId did = ctx.type(tid).as<TypeVariant>().def_id;
    if (const auto it = di.composites.find(did.raw()); it != di.composites.end()) {
        return it->second;
    }
    llvm::StructType* variant_ty = lower_variant(cg, tid);
    if (!variant_ty) {
        return nullptr;
    }
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::StructLayout* layout = dl.getStructLayout(variant_ty);
    const uint64_t size = layout->getSizeInBits();
    const uint32_t align = ctx.layout_for_type(tid).alignment * 8;
    const Def& def = ctx.def(did);
    llvm::DIFile* file = di_file_for_span(cg, def.span);
    llvm::DICompositeType* di_variant
        = di.builder->createStructType(di.cu, variant_ty->getName(), file, dwarf_line(def.span),
                                       size, align, llvm::DINode::FlagZero, nullptr, nullptr);
    di.composites[did.raw()] = di_variant;

    llvm::Type* discrim_ty = variant_ty->getElementType(1);
    llvm::DIDerivedType* discrim = di.builder->createMemberType(
        di_variant, "discriminant", nullptr, 0, size_in_bits(cg, discrim_ty), 0,
        layout->getElementOffsetInBits(1), llvm::DINode::FlagArtificial,
        di_builtin_type(cg, def.as<DefVariant>().type_of_discriminant()));
    llvm::DICompositeType* di_part
        = di.builder->createVariantPart(di_variant, "", file, dwarf_line(def.span), size, align,
                                        llvm::DINode::FlagZero, discrim, {});

    llvm::SmallVector<llvm::Metadata*, 8> variants;
    for (const auto fidx : ctx.ordered_defs_for(did)) {
        const Def& field = ctx.def(fidx);
        // each field's members, at their offsets from the start of the variant. scoped to the
        // variant itself: scoping to the variant part makes llvm emit that part twice
        llvm::DICompositeType* di_field = di.builder->createStructType(
            di_variant, cg.symbol_ref(field.name), di_file_for_span(cg, field.span),
            dwarf_line(field.span), size, align, llvm::DINode::FlagZero, nullptr, nullptr);
        const auto members = field.as<DefVariantField>().members;
        const auto offsets = ctx.offset_slice(ctx.offset_slice_for_def(ctx.def_id(fidx)).as_id());
        llvm::SmallVector<llvm::Metadata*, 4> di_members;
        for (HirSize i = 0; i < members.len(); ++i) {
            const Def& member = ctx.def(members.get(i));
            const TypeId member_tid = member.as<DefVariable>().type_id;
            di_members.push_back(di.builder->createMemberType(
                di_field, cg.symbol_ref(member.name), di_file_for_span(cg, member.span),
                dwarf_line(member.span), size_in_bits(cg, lower_type(cg, member_tid)), 0,
                ctx.offset(offsets.get(i)).raw() * 8, llvm::DINode::FlagZero,
                di_type_for(cg, member_tid)));
        }
        di.builder->replaceArrays(di_field, di.builder->getOrCreateArray(di_members));
        variants.push_back(di.builder->createVariantMemberType(
            di_part, cg.symbol_ref(field.name), di_file_for_span(cg, field.span),
            dwarf_line(field.span), size, align, 0,
            llvm::ConstantInt::get(discrim_ty, field.member_idx), llvm::DINode::FlagZero,
            di_field));
    }
    di.builder->replaceArrays(di_part, di.builder->getOrCreateArray(variants));
    llvm::Metadata* part[] = {di_part};
    di.builder->replaceArrays(di_variant, di.builder->getOrCreateArray(part));
    return di_variant;
}

llvm::DIType* di_type_for(CodeGen& cg, TypeId tid) {
    DebugInfoState& di = cg.get_debug_info();
    Context& ctx = cg.get_hir_context();
    const Type& type = ctx.type(tid);
    const auto canon = type.canonical.raw();
    if (const auto it = di.types.find(canon); it != di.types.end()) {
        return it->second;
    }

    llvm::DIType* result = nullptr;
    if (type.holds<TypeBuiltin>()) {
        result = di_builtin_type(cg, type.as<TypeBuiltin>().type);
    } else if (type.holds<TypeDeftype>()) {
        const TypeDeftype deftype = type.as<TypeDeftype>();
        if (llvm::DIType* base = di_type_for(cg, deftype.true_type)) {
            const Def& def = ctx.def(deftype.definition);
            result = di.builder->createTypedef(base, cg.symbol_ref(def.name),
                                               di_file_for_span(cg, def.span), dwarf_line(def.span),
                                               di.cu);
        }
    } else if (type.holds<TypePtr>() || type.holds<TypeRef>() || type.holds<TypeFnPtr>()) {
        const uint64_t ptr_bits
            = size_in_bits(cg, llvm::PointerType::getUnqual(cg.get_llvm_context()));
        if (type.holds<TypePtr>()) {
            result = di.builder->createPointerType(di_type_for(cg, type.as<TypePtr>().inner),
                                                   ptr_bits);
        } else if (type.holds<TypeRef>()) {
            result = di.builder->createReferenceType(llvm::dwarf::DW_TAG_reference_type,
                                                     di_type_for(cg, type.as<TypeRef>().inner),
                                                     ptr_bits);
        } else {
            const TypeFnPtr fn_ptr = type.as<TypeFnPtr>();
            result = di.builder->createPointerType(
                di_subroutine_type(cg, fn_ptr.param_types, fn_ptr.return_type), ptr_bits);
        }
    } else if (type.holds<TypeStruct>()) {
        return di_struct_type(cg, tid);
    } else if (type.holds<TypeUnion>()) {
        return di_union_type(cg, tid);
    } else if (type.holds<TypeVariant>()) {
        return di_variant_type(cg, tid);
    } else if (type.holds<TypeSlice>()) {
        if (llvm::DIType* elem = di_type_for(cg, type.as<TypeSlice>().inner)) {
            result = di_fat_ptr_type(cg, ("[&]" + elem->getName()).str(), elem);
        }
    } else if (type.holds<TypeArr>()) {
        llvm::Type* ty = lower_type(cg, tid);
        llvm::DIType* elem = di_type_for(cg, type.as<TypeArr>().inner);
        if (ty && elem) {
            llvm::Metadata* range = di.builder->getOrCreateSubrange(
                0, static_cast<int64_t>(type.as<TypeArr>().canonical_size));
            result = di.builder->createArrayType(size_in_bits(cg, ty),
                                                 ctx.layout_for_type(tid).alignment * 8, elem,
                                                 di.builder->getOrCreateArray(range));
        }
    }

    di.types[canon] = result;
    return result;
}

void declare_variable(CodeGen& cg, llvm::DILocalVariable* var, llvm::Value* slot, Span span,
                      llvm::DIScope* scope) {
    DebugInfoState& di = cg.get_debug_info();
    di.builder->insertDeclare(
        slot, var, di.builder->createExpression(),
        llvm::DILocation::get(cg.get_llvm_context(), dwarf_line(span), dwarf_col(span), scope),
        cg.get_builder().GetInsertBlock());
}

} // namespace

void init_debug_info(CodeGen& cg) {
    Context& ctx = cg.get_hir_context();
    if (!ctx.is_debug_build()) {
        return;
    }
    DebugInfoState& di = cg.get_debug_info();
    llvm::Module& mod = cg.get_llvm_mod();
    di.builder = std::make_unique<llvm::DIBuilder>(mod);
    di.cu = di.builder->createCompileUnit(
        llvm::DISourceLanguageName{llvm::dwarf::DW_LANG_C}, di_file_for(cg, Context::root_file()),
        "bearc", false, "", 0, {}, llvm::DICompileUnit::DebugEmissionKind::FullDebug, 0, true,
        false, llvm::DICompileUnit::DebugNameTableKind::None);

    mod.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    if (mod.getTargetTriple().isKnownWindowsMSVCEnvironment()) {
        mod.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    } else {
        mod.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 5);
    }
}

void finalize_debug_info(CodeGen& cg) {
    if (cg.emitting_debug_info()) {
        cg.get_debug_info().builder->finalize();
    }
}

void begin_fn_debug_info(CodeGen& cg, DefId did, llvm::Function* fn) {
    if (!cg.emitting_debug_info()) {
        return;
    }
    Context& ctx = cg.get_hir_context();
    DebugInfoState& di = cg.get_debug_info();
    const Def& def = ctx.def(did);
    const DefFunction& fn_def = def.as<DefFunction>();

    const llvm::StringRef name = cg.symbol_ref(def.name);
    llvm::DIFile* file
        = di_file_for(cg, def.span.is_generated() ? Context::root_file() : def.span.file_id);
    const uint32_t line = dwarf_line(def.span);
    llvm::DISubprogram* sp = di.builder->createFunction(
        file, name, without_root(fn->getName()) == name ? llvm::StringRef{} : fn->getName(), file,
        line, di_subroutine_type(cg, fn_def.param_types, fn_def.return_type), line,
        llvm::DINode::FlagPrototyped,
        llvm::DISubprogram::SPFlagDefinition
            | (fn->hasLocalLinkage() ? llvm::DISubprogram::SPFlagLocalToUnit
                                     : llvm::DISubprogram::SPFlagZero));
    fn->setSubprogram(sp);
    cg.get_fn_state().di_scopes.push_back(sp);
    cg.get_builder().SetCurrentDebugLocation(llvm::DebugLoc{});
}

void declare_param_debug_info(CodeGen& cg, DefId param_did, uint32_t arg_no, llvm::Value* slot) {
    if (!cg.emitting_debug_info()) {
        return;
    }
    const Def& def = cg.get_hir_context().def(param_did);
    llvm::DIType* type = di_type_for(cg, def.as<DefVariable>().type_id);
    if (!type) {
        return;
    }
    llvm::DIScope* scope = cg.get_fn_state().di_scopes.back();
    llvm::DILocalVariable* var = cg.get_debug_info().builder->createParameterVariable(
        scope, cg.symbol_ref(def.name), arg_no, di_file_for_span(cg, def.span),
        dwarf_line(def.span), type);
    declare_variable(cg, var, slot, def.span, scope);
}

void declare_global_debug_info(CodeGen& cg, DefId did, llvm::GlobalVariable* global) {
    if (!cg.emitting_debug_info()) {
        return;
    }
    const Def& def = cg.get_hir_context().def(did);
    llvm::DIType* type = di_type_for(cg, def.as<DefVariable>().type_id);
    if (!type) {
        return;
    }
    DebugInfoState& di = cg.get_debug_info();
    const FnState& state = cg.get_fn_state();
    llvm::DIScope* scope
        = !def.top_level && !state.di_scopes.empty() ? state.di_scopes.front() : di.cu;
    global->addDebugInfo(di.builder->createGlobalVariableExpression(
        scope, def.top_level ? without_root(global->getName()) : cg.symbol_ref(def.name), {},
        di_file_for_span(cg, def.span), dwarf_line(def.span), type, global->hasLocalLinkage()));
}

void push_debug_scope(CodeGen& cg, Span span, IdSlice<DefId> defs) {
    if (!cg.emitting_debug_info()) {
        return;
    }
    Context& ctx = cg.get_hir_context();
    DebugInfoState& di = cg.get_debug_info();
    FnState& state = cg.get_fn_state();

    llvm::DIScope* scope = state.di_scopes.back();
    if (!span.is_generated()) {
        scope = di.builder->createLexicalBlock(scope, di_file_for(cg, span.file_id),
                                               dwarf_line(span), dwarf_col(span));
    }
    state.di_scopes.push_back(scope);

    for (const auto didx : defs) {
        const DefId did = ctx.def_id(didx);
        const Def& def = ctx.def(did);
        const auto it = state.local_slots.find(did.raw());
        if (it == state.local_slots.end() || def.span.is_generated()) {
            continue;
        }
        llvm::DIType* type = di_type_for(cg, def.as<DefVariable>().type_id);
        if (!type) {
            continue;
        }
        llvm::DILocalVariable* var = di.builder->createAutoVariable(
            scope, cg.symbol_ref(def.name), di_file_for(cg, def.span.file_id), dwarf_line(def.span),
            type);
        declare_variable(cg, var, it->second.addr, def.span, scope);
    }
}

void pop_debug_scope(CodeGen& cg) {
    if (cg.emitting_debug_info()) {
        cg.get_fn_state().di_scopes.pop_back();
    }
}

void set_debug_loc(CodeGen& cg, Span span) {
    if (!cg.emitting_debug_info()
        || (span.is_generated() && cg.get_builder().getCurrentDebugLocation())) {
        return;
    }
    cg.get_builder().SetCurrentDebugLocation(
        llvm::DILocation::get(cg.get_llvm_context(), dwarf_line(span), dwarf_col(span),
                              cg.get_fn_state().di_scopes.back()));
}

} // namespace codegen
