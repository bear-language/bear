//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/generic.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/exec_proving.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/type.hpp"
#include "utils/hashing.hpp"
#include <cstddef>

namespace hir {

size_t hash_gen_arg(const Context& ctx, GenericArgId gen_arg_id) {
    Ovld vs{
        [&ctx](TypeId tid) -> size_t { return mix(ctx.type(tid).canonical.raw()); },
        [&ctx](ExecId eid) -> size_t { return hash_exec_with_explicit_equivalence(ctx, eid); },
    };
    return ctx.gen_arg(gen_arg_id).visit(vs);
}

bool equivalent_gen_arg(const Context& ctx, GenericArgId gid1, GenericArgId gid2) {
    const GenericArg g2 = ctx.gen_arg(gid2);
    Ovld vs{
        [&ctx, g2](TypeId tid) -> bool {
            if (!g2.holds<TypeId>()) {
                return false;
            }
            return ctx.equivalent_type(tid, g2.as<TypeId>());
        },
        [&ctx, g2](ExecId eid) -> bool {
            if (!g2.holds<ExecId>()) {
                return false;
            }
            return implicit_equivalent_exec(ctx, eid, g2.as<ExecId>());
        },
    };
    return ctx.gen_arg(gid1).visit(vs);
}

size_t hash_gen_arg_id_slice(const Context& ctx, GenericArgIdSliceId gid) {
    IdSlice<GenericArgId> slice = ctx.gen_arg_id_slice(gid);
    size_t h = 0;
    for (auto gidx = slice.begin(); gidx != slice.end(); ++gidx) {
        h = transform(h, hash_gen_arg(ctx, ctx.gen_arg_id(gidx)));
    }
    return h;
}

bool equivalent_gen_arg_id_slice(const Context& ctx, GenericArgIdSliceId sid1,
                                 GenericArgIdSliceId sid2) {
    const IdSlice<GenericArgId> s1 = ctx.gen_arg_id_slice(sid1);
    const IdSlice<GenericArgId> s2 = ctx.gen_arg_id_slice(sid2);
    if (s1.len() != s2.len()) {
        return false;
    }
    for (size_t i = 0; i < s1.len(); ++i) {
        if (!equivalent_gen_arg(ctx, ctx.gen_arg_id(s1.get(i)), ctx.gen_arg_id(s2.get(i)))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] CanonicalGenericArgsId
exec_vec_to_canonical_arg_id(Context& ctx, const llvm::SmallVectorImpl<ExecId>& exec_vec) {
    llvm::SmallVector<GenericArgId> gen_arg_vec{};

    for (const ExecId e : exec_vec) {
        gen_arg_vec.push_back(ctx.emplace_generic_arg(e));
    }

    return ctx.canonical_gen_args(ctx.emplace_generic_arg_id_slice(ctx.freeze_id_vec(gen_arg_vec)));
}

void CanonicalComptArgsTable::rehash(size_t new_capacity) {
    Entry** new_buckets = arena.alloc_as<Entry**>(sizeof(Entry*) * new_capacity);
    memset(static_cast<void*>(new_buckets), 0, new_capacity * sizeof(Entry*));
    for (size_t i = 0; i < this->capacity; i++) {
        Entry* curr = this->buckets[i];
        while (curr) {
            Entry* next = curr->next;
            // just move curr into the new chain
            put_new_head_on_chain(new_buckets + index(curr->hash, new_capacity), curr);
            curr = next;
        }
    }
    this->capacity = new_capacity;
    this->buckets = new_buckets; // don't delete old buckets since arena will clean up later
}

bool CanonicalComptArgsTable::same_structure(GenericArgIdSliceId gid1,
                                             GenericArgIdSliceId gid2) const {
    return equivalent_gen_arg_id_slice(context, gid1, gid2);
}

size_t CanonicalComptArgsTable::hash(GenericArgIdSliceId id) const {
    return hash_gen_arg_id_slice(context, id);
}

size_t CanonicalComptArgsTable::index(size_t hash, size_t cap) { return hash % cap; }

void CanonicalComptArgsTable::put_new_head_on_chain(Entry** chain, Entry* new_entry) {
    assert(chain);
    new_entry->next = *chain;
    *chain = new_entry;
}

void CanonicalComptArgsTable::insert(GenericArgIdSliceId id, CanonicalGenericArgsId cid) {
    size_t hash_val = hash(id);
    Entry** chain = this->buckets + index(hash_val, this->capacity);
    Entry* new_entry = arena.alloc_type<Entry>();
    ::new (new_entry) Entry{id, cid, hash_val, nullptr};
    put_new_head_on_chain(chain, new_entry);
    ++this->count;
}

CanonicalComptArgsTable::CanonicalComptArgsTable(Context& context, DataArena& arena,
                                                 HirSize capacity)
    : context{context}, arena{arena}, count{}, capacity{capacity} {
    this->capacity = (capacity > DEFAULT_CAP) ? capacity : DEFAULT_CAP;
    buckets = arena.alloc_as<Entry**>(this->capacity * sizeof(Entry*));

    // zero-init buckets
    memset(static_cast<void*>(buckets), 0, this->capacity * sizeof(Entry*));
}

OptId<CanonicalGenericArgsId> CanonicalComptArgsTable::at(GenericArgIdSliceId id) const {
    size_t hash_val = hash(id);
    Entry* curr = this->buckets[index(hash_val, this->capacity)];
    while (curr) {
        if (hash_val == curr->hash && same_structure(curr->key_id, id)) {
            return curr->val;
        }
        curr = curr->next;
    }
    return {};
}

CanonicalGenericArgsId CanonicalComptArgsTable::canonical(GenericArgIdSliceId id) {
    // already cid
    OptId<CanonicalGenericArgsId> maybe_cid = this->at(id);
    if (maybe_cid.has_value()) {
        return maybe_cid.as_id();
    }
    if (static_cast<double>(this->count + 1) > LOAD_FACTOR * static_cast<double>(this->capacity)) {
        this->rehash(static_cast<size_t>(GROWTH_FACTOR * static_cast<double>(this->capacity)));
    }
    // get new cid and set backward/forward pointing:
    // forward: tid -> cid (in this table)
    // backward: cid -> tid (first mention, for structural reversal of any abitrary cid)
    const CanonicalGenericArgsId new_cid = context.emplace_and_get_canonical_gen_args_slice_id(id);
    this->insert(id, new_cid);
    return new_cid;
}

static std::string gen_arg_slice_to_str(Context& ctx, IdSlice<GenericArgId> args_slice,
                                        TypeToStringState& state) {
    std::string str{};
    str.reserve(7 * args_slice.len()); // decent size, limit uneeded allocs
                                       // 7 here becuz 2 * 14 = 14 chars fits in SSO
    str += "::";
    if (args_slice.len() > 1) {
        str += '<';
    }
    for (HirSize i = 0; i < args_slice.len(); ++i) {
        str += gen_arg_to_str(ctx, ctx.gen_arg_id(args_slice.get(i)), state);
        if (i != args_slice.len() - 1) {
            str += ", ";
        }
    }
    if (args_slice.len() > 1) {
        str += '>';
    }
    return str;
}

std::string gen_args_to_str(Context& ctx, GenericArgIdSliceId args_id, TypeToStringState& state) {
    return gen_arg_slice_to_str(ctx, ctx.gen_arg_id_slice(args_id), state);
}

std::string gen_args_to_str(Context& ctx, GenericArgIdSliceId args_id, DefId instance_did,
                            TypeToStringState& state) {
    const auto args_slice = ctx.gen_arg_id_slice(args_id);
    HirSize len = args_slice.len();
    if (const auto maybe_params = ctx.try_generic_params_for_instance_def(instance_did)) {
        assert(maybe_params->len() == len);
        const auto is_default = [&ctx, &maybe_params, &args_slice](HirSize i) {
            const auto maybe_default
                = ctx.gen_param_default(ctx.gen_param_id(maybe_params->get(i)));
            return maybe_default.has_value()
                   && equivalent_gen_arg(ctx, ctx.gen_arg_id(args_slice.get(i)),
                                         maybe_default.as_id());
        };
        while (len > 0 && is_default(len - 1)) {
            --len;
        }
    }
    return len > 0 ? gen_arg_slice_to_str(ctx, args_slice.sub_slice_n(len), state) : "";
}

std::string gen_args_to_str(Context& ctx, GenericArgIdSliceId args_id, DefId instance_did) {
    TypeToStringState state{.nodes_left = TypeToString<DoConsiderMut>::MAX_NODES};
    return gen_args_to_str(ctx, args_id, instance_did, state);
}

std::string gen_arg_to_str(Context& ctx, GenericArgId arg_id, TypeToStringState& state) {
    GenericArg garg = ctx.gen_arg(arg_id);
    if (garg.holds<TypeId>()) {
        return TypeToString<DoConsiderMut>{ctx, state}.nested(garg.as<TypeId>());
    }
    const ExecId eid = garg.as<ExecId>();
    if (state.fully_qualified && ctx.exec(eid).holds<ExecFnPtr>()) {
        return fully_qualified_name(ctx, ctx.exec(eid).as<ExecFnPtr>().func_def_id, state);
    }
    return exec_to_string(ctx, eid);
}

std::string gen_param_to_string(Context& ctx, GenericParamId gid) {
    const auto& gp = ctx.gen_param(gid);
    std::string str;
    if (gp.holds<GenericParamType>()) {
        str += ctx.symbol(gp.name);
        for (const auto didx : gp.as<GenericParamType>().contracts) {
            str += ctx.symbol_id_slice_to_string(ctx.canonical_name(ctx.def_id(didx)));
            if (didx != gp.as<GenericParamType>().contracts.last_elem()) {
                str += " + ";
            }
        }
        return str;
    }
    // holds<GenericParamVariable>()
    str += type_to_string(ctx, gp.as<GenericParamVariable>().type);
    str += ' ';
    str += ctx.symbol(gp.name);
    return str;
}
std::string gen_params_to_string(Context& ctx, IdSlice<GenericParamId> gid_slice) {
    std::string str;
    str += '<';
    for (const auto gidx : gid_slice) {
        str += gen_param_to_string(ctx, ctx.gen_param_id(gidx));
        if (gidx != gid_slice.last_elem()) {
            str += ", ";
        }
    }
    str += '>';
    return str;
}

} // namespace hir
