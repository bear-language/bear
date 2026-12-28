//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/codegen/llvm/c_abi.hpp"
#include "compiler/codegen/llvm/codegen.hpp"
#include "compiler/codegen/llvm/value.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/type.hpp"
#include "llvm/ABI/FunctionInfo.h"
#include "llvm/ABI/IRTypeMapper.h"
#include "llvm/ABI/TargetInfo.h"
#include "llvm/ABI/Types.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Allocator.h"

namespace codegen {

namespace {

namespace abi = llvm::abi;

/// akin to clang's QualTypeMapper
class AbiTypeMapper {
    CodeGen& cg;
    hir::Context& ctx;
    abi::TypeBuilder& builder;
    uint64_t word_bits;

    const abi::Type* pointer() {
        return builder.getPointerType(word_bits, llvm::Align{word_bits / 8});
    }

    const abi::Type* integer(uint64_t bits, bool is_signed) {
        return builder.getIntegerType(bits, llvm::Align{std::max<uint64_t>(bits / 8, 1)},
                                      is_signed);
    }

    const abi::Type* fat_pointer() {
        const abi::FieldInfo fields[]
            = {abi::FieldInfo{pointer()}, abi::FieldInfo{integer(word_bits, false), word_bits}};
        return builder.getRecordType(fields, llvm::TypeSize::getFixed(word_bits * 2),
                                     llvm::Align{word_bits / 8}, abi::StructPacking::Default, {},
                                     {}, abi::RecordFlags::CanPassInRegisters);
    }

    const abi::Type* record(hir::TypeId tid, hir::DefId did, bool is_union) {
        const hir::Layout layout = ctx.layout_for_type(tid);
        llvm::SmallVector<abi::FieldInfo, 8> fields{};
        const auto members = ctx.ordered_defs_for(did);
        for (hir::HirSize i = 0; i < members.len(); ++i) {
            const auto maybe_var = ctx.def(members.get(i)).try_as<hir::DefVariable>();
            if (!maybe_var) {
                continue;
            }
            const hir::TypeId member_tid = maybe_var.value().type_id;
            llvm::Type* member_ty = lower_type(cg, member_tid);
            if (!member_ty) {
                return nullptr;
            }
            if (is_empty_type(cg, member_ty)) {
                continue;
            }
            const abi::Type* member = map(member_tid, true);
            if (!member) {
                return nullptr;
            }
            const uint64_t offset
                = is_union
                      ? 0
                      : ctx.offset(ctx.offset_slice(ctx.offset_slice_for_type(tid).as_id()).get(i))
                            .raw();
            fields.emplace_back(member, offset * 8);
        }
        const auto size = llvm::TypeSize::getFixed(uint64_t{layout.width} * 8);
        const llvm::Align align{layout.alignment};
        return is_union ? builder.getUnionType(fields, size, align, abi::StructPacking::Default,
                                               abi::RecordFlags::CanPassInRegisters)
                        : builder.getRecordType(fields, size, align, abi::StructPacking::Default,
                                                {}, {}, abi::RecordFlags::CanPassInRegisters);
    }

  public:
    AbiTypeMapper(CodeGen& cg, abi::TypeBuilder& builder)
        : cg{cg}, ctx{cg.get_hir_context()}, builder{builder},
          word_bits{uint64_t{ctx.register_size_bytes()} * 8} {}

    const abi::Type* map(hir::TypeId tid, bool in_memory = false) {
        using hir::builtin_type;
        tid = strip_deftypes(cg, tid);
        const hir::Type type = ctx.type(tid);
        if (const auto bt = builtin_of(cg, tid)) {
            switch (bt.value()) {
            case builtin_type::boolean:
                return integer(in_memory ? 8 : 1, false);
            case builtin_type::f32:
                return builder.getFloatType(llvm::APFloat::IEEEsingle(), llvm::Align{4});
            case builtin_type::f64:
                return builder.getFloatType(llvm::APFloat::IEEEdouble(), llvm::Align{8});
            case builtin_type::str:
                return fat_pointer();
            case builtin_type::nullpointer:
                return pointer();
            default:
                return integer(lower_builtin_type(cg, bt.value())->getIntegerBitWidth(),
                               builtin_is_signed_int(bt.value()));
            }
        }
        if (type.holds<hir::TypePtr>() || type.holds<hir::TypeRef>()
            || type.holds<hir::TypeFnPtr>()) {
            return pointer();
        }
        if (type.holds<hir::TypeSlice>()) {
            return fat_pointer();
        }
        if (type.holds<hir::TypeArr>()) {
            const abi::Type* inner = map(type.as<hir::TypeArr>().inner, true);
            const uint64_t len = type.as<hir::TypeArr>().canonical_size;
            return inner ? builder.getArrayType(inner, len, inner->getSizeInBits() * len) : nullptr;
        }
        if (type.holds<hir::TypeStruct>()) {
            return record(tid, type.as<hir::TypeStruct>().def_id, false);
        }
        if (type.holds<hir::TypeUnion>()) {
            return record(tid, type.as<hir::TypeUnion>().def_id, true);
        }
        return nullptr;
    }
};

} // namespace

llvm::SmallVector<std::pair<llvm::Type*, uint64_t>, 2>
CAbiValue::parts(const llvm::DataLayout& dl) const {
    auto* struct_ty = llvm::dyn_cast<llvm::StructType>(coerced);
    if (!struct_ty) {
        return {{coerced, offset}};
    }
    llvm::SmallVector<std::pair<llvm::Type*, uint64_t>, 2> out{};
    for (auto i = 0u; i < struct_ty->getNumElements(); ++i) {
        out.emplace_back(struct_ty->getElementType(i),
                         offset + dl.getStructLayout(struct_ty)->getElementOffset(i));
    }
    return out;
}

bool is_c_function(CodeGen& cg, hir::DefId did) {
    return cg.get_hir_context().def(did).abi == hir::abi_lang::c;
}

std::string c_symbol_name(CodeGen& cg, llvm::StringRef name) {
    const llvm::Triple& triple = cg.get_llvm_mod().getTargetTriple();
    // the unsuffixed ones use the old 32-bit inode structs
    static const llvm::StringSet<> inode64{
        "alphasort",  "fdopendir", "fstat",   "fstatat", "fstatfs", "getfsstat",
        "getmntinfo", "glob",      "lstat",   "opendir", "readdir", "readdir_r",
        "rewinddir",  "scandir",   "seekdir", "stat",    "statfs",  "telldir"};
    const bool suffixed = triple.isMacOSX() && triple.isX86_64() && inode64.contains(name);
    return suffixed ? (name + "$INODE64").str() : name.str();
}

std::optional<CSignature> c_signature_for(CodeGen& cg, hir::DefId did,
                                          llvm::ArrayRef<hir::TypeId> variadic_args) {
    // TODO win64, aarch64
    if (const llvm::Triple& triple = cg.get_llvm_mod().getTargetTriple();
        !triple.isX86_64() || triple.isX32() || triple.isOSWindows()) {
        return std::nullopt;
    }
    hir::Context& ctx = cg.get_hir_context();
    llvm::LLVMContext& lctx = cg.get_llvm_context();
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const auto fn_def = ctx.def(did).as<hir::DefFunction>();

    llvm::BumpPtrAllocator allocator{};
    abi::TypeBuilder builder{allocator};
    AbiTypeMapper mapper{cg, builder};
    abi::IRTypeMapper ir_mapper{lctx, dl};

    CSignature sig{};
    llvm::SmallVector<const abi::Type*, 8> abi_params{};
    const auto add_param = [&](hir::TypeId tid) -> bool {
        const abi::Type* abi_ty = mapper.map(tid);
        if (!abi_ty) {
            return false;
        }
        abi_params.push_back(abi_ty);
        sig.params.push_back(CAbiValue{.type = lower_type(cg, tid)});
        sig.has_aggregate |= sig.params.back().type->isAggregateType();
        return true;
    };
    for (const auto tidx : fn_def.param_types) {
        if (!add_param(ctx.type_id(tidx))) {
            return std::nullopt;
        }
    }
    const unsigned fixed_cnt = abi_params.size();
    for (const hir::TypeId tid : variadic_args) {
        if (!add_param(tid)) {
            return std::nullopt;
        }
    }
    const abi::Type* abi_ret = builder.getVoidType();
    if (fn_def.return_type.has_value()) {
        abi_ret = mapper.map(fn_def.return_type.as_id());
        if (!abi_ret) {
            return std::nullopt;
        }
        sig.ret.type = lower_type(cg, fn_def.return_type.as_id());
        sig.has_aggregate |= sig.ret.type->isAggregateType();
    }

    const auto info = abi::FunctionInfo::create(llvm::CallingConv::C, abi_ret, abi_params,
                                                fn_def.variadic ? std::optional<unsigned>{fixed_cnt}
                                                                : std::nullopt);
    abi::createX86_64TargetInfo(builder, abi::X86AVXABILevel::None, true, abi::ABICompatInfo{})
        ->computeInfo(*info);

    const auto fill = [&](CAbiValue& value, const abi::ArgInfo& arg) {
        if (arg.isIndirect()) {
            value.how = CAbiValue::pass::indirect;
        } else if (!arg.isIgnore()) {
            value.how = CAbiValue::pass::direct;
            value.coerced
                = arg.getCoerceToType() ? ir_mapper.convertType(arg.getCoerceToType()) : value.type;
            value.offset = arg.getDirectOffset();
        }
    };
    const auto ext_attr = [](const abi::ArgInfo& arg) {
        return arg.isSignExt() ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
    };

    llvm::SmallVector<llvm::Type*, 8> param_tys{};
    fill(sig.ret, info->getReturnInfo());
    llvm::Type* ret_ty = llvm::Type::getVoidTy(lctx);
    if (sig.ret.how == CAbiValue::pass::indirect) {
        param_tys.push_back(llvm::PointerType::getUnqual(lctx));
        llvm::AttrBuilder attrs{lctx};
        attrs.addStructRetAttr(sig.ret.type);
        attrs.addAlignmentAttr(info->getReturnInfo().getIndirectAlign());
        attrs.addAttribute(llvm::Attribute::NoAlias);
        sig.attrs = sig.attrs.addParamAttributes(lctx, 0, attrs);
    } else if (sig.ret.how == CAbiValue::pass::direct) {
        ret_ty = sig.ret.coerced;
        if (info->getReturnInfo().isExtend()) {
            sig.attrs = sig.attrs.addRetAttribute(lctx, ext_attr(info->getReturnInfo()));
        }
    }

    unsigned fixed_ir_cnt = param_tys.size();
    for (auto i = 0u; i < sig.params.size(); ++i) {
        CAbiValue& param = sig.params[i];
        const abi::ArgInfo& arg = info->getArgInfo(i).Info;
        fill(param, arg);
        if (param.how == CAbiValue::pass::indirect) {
            llvm::AttrBuilder attrs{lctx};
            attrs.addByValAttr(param.type);
            attrs.addAlignmentAttr(arg.getIndirectAlign());
            sig.attrs = sig.attrs.addParamAttributes(lctx, param_tys.size(), attrs);
            param_tys.push_back(llvm::PointerType::getUnqual(lctx));
        } else if (param.how == CAbiValue::pass::direct) {
            if (arg.isExtend()) {
                sig.attrs = sig.attrs.addParamAttribute(lctx, param_tys.size(), ext_attr(arg));
            }
            for (const auto& [ty, _] : param.parts(dl)) {
                param_tys.push_back(ty);
            }
        }
        if (i < fixed_cnt) {
            fixed_ir_cnt = param_tys.size();
        }
    }
    param_tys.truncate(fixed_ir_cnt);
    sig.fn_ty = llvm::FunctionType::get(ret_ty, param_tys, fn_def.variadic);
    return sig;
}

/// - returns null if the parts fit in the type's own memory
static llvm::AllocaInst* oversized_slot(CodeGen& cg, const CAbiValue& value) {
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const auto [last_ty, last_offset] = value.parts(dl).back();
    const uint64_t end = last_offset + dl.getTypeStoreSize(last_ty);
    if (end <= dl.getTypeAllocSize(value.type)) {
        return nullptr;
    }
    llvm::BasicBlock& entry = cg.get_fn_state().fn->getEntryBlock();
    auto* slot = llvm::IRBuilder<>{&entry, entry.getFirstInsertionPt()}.CreateAlloca(
        llvm::ArrayType::get(cg.get_builder().getInt8Ty(), end));
    slot->setAlignment(std::max(llvm::Align{8}, dl.getABITypeAlign(value.type)));
    return slot;
}

void load_c_parts(CodeGen& cg, const CAbiValue& value, llvm::Value* addr,
                  llvm::SmallVectorImpl<llvm::Value*>& out) {
    auto& b = cg.get_builder();
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::Align align = dl.getABITypeAlign(value.type);
    if (llvm::AllocaInst* slot = oversized_slot(cg, value)) {
        b.CreateMemCpy(slot, slot->getAlign(), addr, align, dl.getTypeAllocSize(value.type));
        addr = slot;
    }
    for (const auto& [ty, offset] : value.parts(dl)) {
        out.push_back(b.CreateAlignedLoad(ty,
                                          b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), addr, offset),
                                          llvm::commonAlignment(align, offset)));
    }
}

void store_c_parts(CodeGen& cg, const CAbiValue& value, llvm::ArrayRef<llvm::Value*> parts,
                   llvm::Value* addr) {
    auto& b = cg.get_builder();
    const llvm::DataLayout& dl = cg.get_llvm_mod().getDataLayout();
    const llvm::Align align = dl.getABITypeAlign(value.type);
    llvm::AllocaInst* slot = oversized_slot(cg, value);
    llvm::Value* into = slot ? slot : addr;
    for (const auto& [part, info] : llvm::zip_equal(parts, value.parts(dl))) {
        b.CreateAlignedStore(part, b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), into, info.second),
                             llvm::commonAlignment(align, info.second));
    }
    if (slot) {
        b.CreateMemCpy(addr, align, slot, slot->getAlign(), dl.getTypeAllocSize(value.type));
    }
}

} // namespace codegen
