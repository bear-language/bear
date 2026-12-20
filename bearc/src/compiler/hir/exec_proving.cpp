//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/exec_proving.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/indexing.hpp"
#include "utils/hashing.hpp"
#include <algorithm>
#include <cstddef>

namespace hir {

std::optional<CanonicalIntegralRange> try_canonical_integral_range(const Context& ctx,
                                                                   const ExecRange& range) {
    const Exec& start_exec = ctx.exec(range.start);
    const Exec& end_exec = ctx.exec(range.end);
    if (!start_exec.holds<ExecConst>() || !end_exec.holds<ExecConst>()) {
        return {};
    }
    for (const bool is_signed : {true, false}) {
        const auto start = try_integral_key(start_exec.as<ExecConst>(), is_signed);
        const auto end = try_integral_key(end_exec.as<ExecConst>(), is_signed);
        if (!start.has_value() || !end.has_value()) {
            continue;
        }
        CanonicalIntegralRange canon{
            .start = start.value(), .last = end.value(), .empty = false, .is_signed = is_signed};
        if (!range.inclusive) {
            if (start.value() < end.value()) {
                canon.last = end.value() - 1;
            } else if (start.value() > end.value()) {
                canon.last = end.value() + 1;
            } else {
                canon.last = start.value();
                canon.empty = true;
            }
        }
        return canon;
    }
    return {};
}

namespace {

template <equivalence Kind> bool equivalent_exec_impl(const Context& ctx, ExecId eid1, ExecId eid2);

template <equivalence Kind>
bool equivalent_exec_slice_impl(const Context& ctx, IdSlice<ExecId> s1, IdSlice<ExecId> s2) {
    if (s1.len() != s2.len()) {
        return false;
    }
    for (auto i = 0u; i < s1.len(); ++i) {
        if (!equivalent_exec_impl<Kind>(ctx, ctx.exec_id(s1.get(i)), ctx.exec_id(s2.get(i)))) {
            return false;
        }
    }
    return true;
}

template <equivalence E> bool equivalent_list_impl(const Context& ctx, ExecId eid1, ExecId eid2) {
    const Exec& l1 = ctx.exec(eid1);
    const Exec& l2 = ctx.exec(eid2);
    if (!l2.is_list() || l1.list_len() != l2.list_len()) {
        return false;
    }
    const auto tid1 = l1.list_elem_tid();
    const auto tid2 = l2.list_elem_tid();
    if (tid1.has_value() && tid2.has_value() && !ctx.equivalent_type(tid1.as_id(), tid2.as_id())) {
        return false;
    }
    const size_t len = l1.holds_same<ExecArrayInit>(l2) ? 1 : l1.list_len();
    for (size_t i = 0; i < len; ++i) {
        if (!equivalent_exec_impl<E>(ctx, l1.list_elem(ctx, i), l2.list_elem(ctx, i))) {
            return false;
        }
    }
    return true;
}

template <equivalence E> bool equivalent_exec_impl(const Context& ctx, ExecId eid1, ExecId eid2) {

    if (eid1 == eid2) {
        return true;
    }

    const Exec& other = ctx.exec(eid2);

    auto vs = Ovld{
        [&other, &ctx](const ExecBlock& t) -> bool {
            if (!other.holds<ExecBlock>()) {
                return false;
            };
            const Block& this_block = ctx.block(t.block_id);
            const Block& other_block = ctx.block(other.as<ExecBlock>().block_id);
            return equivalent_exec_slice_impl<E>(ctx, this_block.execs, other_block.execs);
        },
        [&other, &ctx](const ExecBranch& t) -> bool {
            if (!other.holds<ExecBranch>()) {
                return false;
            };
            const auto o = other.as<ExecBranch>();
            if (t.else_block.has_value() != o.else_block.has_value()) {
                return false;
            }
            return equivalent_exec_impl<E>(ctx, t.condition, o.condition)
                   && equivalent_exec_impl<E>(ctx, t.then_block, o.then_block)
                   && (t.else_block.empty()
                       || equivalent_exec_impl<E>(ctx, t.else_block.as_id(), o.else_block.as_id()));
        },
        [&other, &ctx](const ExecJump& t) -> bool {
            if (!other.holds<ExecJump>()) {
                return false;
            };
            const auto o = other.as<ExecJump>();
            return t.spot == o.spot && equivalent_exec_impl<E>(ctx, t.block, o.block);
        },
        [&other, &ctx](const ExecLoop& t) -> bool {
            if (!other.holds<ExecLoop>()) {
                return false;
            }
            const auto o = other.as<ExecLoop>();
            const auto opt_equivalent = [&ctx](OptId<ExecId> a, OptId<ExecId> b) {
                if (a.has_value() != b.has_value()) {
                    return false;
                }
                return a.empty() || equivalent_exec_impl<E>(ctx, a.as_id(), b.as_id());
            };
            return t.has_break == o.has_break && opt_equivalent(t.condition, o.condition)
                   && opt_equivalent(t.update, o.update)
                   && equivalent_exec_impl<E>(ctx, t.body, o.body);
        },
        [&other, &ctx](const ExecReturn& t) -> bool {
            if (!other.holds<ExecReturn>()) {
                return false;
            };
            const auto o = other.as<ExecReturn>();
            if (t.return_value != o.return_value) {
                return false;
            }
            if (!o.return_value && !t.return_value) {
                return true;
            }
            return equivalent_exec_impl<E>(ctx, t.return_value.as_id(), o.return_value.as_id());
        },
        [](const ExecPanic&) -> bool { return false; },
        [&ctx, &other](const ExecYield& t) -> bool {
            if (!other.holds<ExecYield>()) {
                return false;
            };
            const auto o = other.as<ExecYield>();
            if (t.yield_value != o.yield_value) {
                return false;
            }
            if (!o.yield_value && !t.yield_value) {
                return true;
            }
            return equivalent_exec_impl<E>(ctx, t.yield_value.as_id(), o.yield_value.as_id());
        },
        [&other, &ctx](const ExecRange t) -> bool {
            if (!other.holds<ExecRange>()) {
                return false;
            }

            const ExecRange o = other.as<ExecRange>();
            if (t.inclusive == o.inclusive) {
                return equivalent_exec_impl<E>(ctx, t.start, o.start)
                       && equivalent_exec_impl<E>(ctx, t.end, o.end);
            }
            const auto c1 = try_canonical_integral_range(ctx, t);
            const auto c2 = try_canonical_integral_range(ctx, o);
            return c1.has_value() && c2.has_value() && c1.value() == c2.value()
                   && equivalent_exec_impl<E>(ctx, t.start, o.start);
        },
        [&other, &ctx](const ExecUnionInit& t) -> bool {
            if (!other.holds<ExecUnionInit>()) {
                return false;
            }

            if (t.union_def_id != other.as<ExecUnionInit>().union_def_id) {
                return false;
            }

            if (t.active_member_idx != other.as<ExecUnionInit>().active_member_idx) {
                return false;
            }

            return equivalent_exec_impl<E>(ctx, t.member_init,
                                           other.as<ExecUnionInit>().member_init);
        },
        [&other, &ctx](const ExecVariantInit& t) -> bool {
            if (!other.holds<ExecVariantInit>()) {
                return false;
            }
            if (t.variant_def_id != other.as<ExecVariantInit>().variant_def_id) {
                return false;
            }

            if (t.active_member_idx != other.as<ExecVariantInit>().active_member_idx) {
                return false;
            }

            return equivalent_exec_impl<E>(ctx, t.payload_init,
                                           other.as<ExecVariantInit>().payload_init);
        },
        [&other, &ctx](const ExecStructInit& t) -> bool {
            if (!other.holds<ExecStructInit>()) {
                return false;
            }

            const auto o = other.as<ExecStructInit>();

            if (t.anonymous != o.anonymous) {
                return false;
            }

            if (!t.anonymous && t.struct_def_id != o.struct_def_id) {
                return false;
            }

            // malformed guard
            if (t.member_inits.len() != o.member_inits.len()) {
                return false;
            }

            // compare each member init sequentially and just ret false if a single one disagrees
            for (HirSize i = 0; i < o.member_inits.len(); ++i) {
                if (!equivalent_exec_impl<E>(ctx, ctx.exec_id(o.member_inits.get(i)),
                                             ctx.exec_id(t.member_inits.get(i)))) {
                    return false;
                }
            }

            return true;
        },
        [&other](const ExecVariable& t) -> bool {
            if (!other.holds<ExecVariable>()) {
                return false;
            }
            const auto o = other.as<ExecVariable>();

            return t.def_id == o.def_id;
        },
        [&other](const ExecComptConstant& t) -> bool {
            if (!other.holds<ExecComptConstant>()) {
                return false;
            }
            const auto o = other.as<ExecComptConstant>();
            if constexpr (E == equivalence::implicit) {
                if (o.hash_identity() != t.hash_identity()) {
                    return false;
                }
            } else {
                if (o.value.index() != t.value.index()) {
                    return false;
                }
            }
            return t.to_size() == o.to_size();
        },
        [&](const ExecListLiteral&) -> bool { return equivalent_list_impl<E>(ctx, eid1, eid2); },
        [&](const ExecArrayInit&) -> bool { return equivalent_list_impl<E>(ctx, eid1, eid2); },
        [&other, &ctx](const ExecVariantFieldInit& t) -> bool {
            if (!other.holds<ExecVariantFieldInit>()) {
                return false;
            }

            const auto o = other.as<ExecVariantFieldInit>();

            if (t.variant_field_def_id != o.variant_field_def_id) {
                return false;
            }

            // malformed guard
            if (t.member_inits.len() != o.member_inits.len()) {
                return false;
            }

            // compare each member init sequentially and just ret false if a single one disagrees
            for (HirSize i = 0; i < o.member_inits.len(); ++i) {
                if (!equivalent_exec_impl<E>(ctx, ctx.exec_id(o.member_inits.get(i)),
                                             ctx.exec_id(t.member_inits.get(i)))) {
                    return false;
                }
            }

            return true;
        },
        [&other, &ctx](const ExecFnPtr& t) -> bool {
            if (!other.holds<ExecFnPtr>()) {
                return false;
            }
            if (other.as<ExecFnPtr>().fn_ptr_tid.has_value() != t.fn_ptr_tid.has_value()) {
                return false;
            }
            // both don't have tids
            if (t.fn_ptr_tid.empty()) {
                return true;
            }
            return ctx.equivalent_type(t.fn_ptr_tid.as_id(),
                                       other.as<ExecFnPtr>().fn_ptr_tid.as_id());
        },
        [&ctx, &other](const ExecAssignment& t) -> bool {
            if (!other.holds<ExecAssignment>()) {
                return false;
            }
            const auto o = other.as<ExecAssignment>();
            return t.drop_old_glue == o.drop_old_glue && t.drop_flag == o.drop_flag
                   && equivalent_exec_impl<E>(ctx, t.lhs, o.lhs)
                   && equivalent_exec_impl<E>(ctx, t.rhs, o.rhs);
        },
        [&ctx, &other](const ExecMemberAccess& t) -> bool {
            if (!other.holds<ExecMemberAccess>()) {
                return false;
            }
            const auto o = other.as<ExecMemberAccess>();
            return o.member == t.member && equivalent_exec_impl<E>(ctx, t.owner, o.owner);
        },
        [&ctx, &other](const ExecBinary& t) -> bool {
            if (!other.holds<ExecBinary>()) {
                return false;
            }
            const auto o = other.as<ExecBinary>();
            return t.op == o.op && equivalent_exec_impl<E>(ctx, t.lhs, o.lhs)
                   && equivalent_exec_impl<E>(ctx, o.rhs, t.rhs);
        },
        [&ctx, &other](const ExecCast& t) -> bool {
            if (!other.holds<ExecCast>()) {
                return false;
            }
            const auto o = other.as<ExecCast>();
            return ctx.equivalent_type(o.target_tid, t.target_tid)
                   && equivalent_exec_impl<E>(ctx, o.exec, t.exec);
        },
        [&ctx, &other](const ExecSubscript& t) -> bool {
            if (!other.holds<ExecSubscript>()) {
                return false;
            }
            const auto o = other.as<ExecSubscript>();
            return equivalent_exec_impl<E>(ctx, o.base, t.base)
                   && equivalent_exec_impl<E>(ctx, o.index, t.index);
        },
        [&ctx, &other](const ExecSlice& t) -> bool {
            if (!other.holds<ExecSlice>()) {
                return false;
            }
            const auto o = other.as<ExecSlice>();
            if (o.range.has_value() != t.range.has_value()
                || !ctx.equivalent_type(o.slice_tid, t.slice_tid)
                || !equivalent_exec_impl<E>(ctx, o.base, t.base)) {
                return false;
            }
            return !t.range.has_value()
                   || equivalent_exec_impl<E>(ctx, o.range.as_id(), t.range.as_id());
        },
        [&ctx, &other](const ExecFnCall& t) -> bool {
            if (!other.holds<ExecFnCall>()) {
                return false;
            }
            const auto o = other.as<ExecFnCall>();
            return equivalent_exec_impl<E>(ctx, o.callee, t.callee)
                   && equivalent_exec_slice_impl<E>(ctx, o.args, t.args);
        },
        [&other](const ExecBorrow& t) -> bool {
            if (!other.holds<ExecBorrow>()) {
                return false;
            }
            const auto o = other.as<ExecBorrow>();
            return o.borrowee == t.borrowee;
        },
        [&ctx, &other](const ExecDeref& t) -> bool {
            if (!other.holds<ExecDeref>()) {
                return false;
            }
            const auto o = other.as<ExecDeref>();
            return o.read == t.read && equivalent_exec_impl<E>(ctx, o.dereferenced, t.dereferenced);
        },
        [&ctx, &other](const ExecAddrOf& t) -> bool {
            if (!other.holds<ExecAddrOf>()) {
                return false;
            }
            const auto o = other.as<ExecAddrOf>();
            return equivalent_exec_impl<E>(ctx, t.addressed, o.addressed);
        },
        [&ctx, &other](const ExecMatch& t) -> bool {
            if (!other.holds<ExecMatch>()) {
                return false;
            }
            const auto o = other.as<ExecMatch>();
            return equivalent_exec_impl<E>(ctx, t.scrutinee, o.scrutinee)
                   && equivalent_exec_slice_impl<E>(ctx, t.branches, o.branches);
        },
        [&ctx, &other](const ExecMatchBranch& t) -> bool {
            if (!other.holds<ExecMatchBranch>()) {
                return false;
            }
            const auto o = other.as<ExecMatchBranch>();
            return equivalent_exec_slice_impl<E>(ctx, t.patterns, o.patterns)
                   && equivalent_exec_impl<E>(ctx, t.body, o.body);
        },
        [&ctx, &other](const ExecTernaryIf& t) -> bool {
            if (!other.holds<ExecTernaryIf>()) {
                return false;
            }
            const auto o = other.as<ExecTernaryIf>();
            return equivalent_exec_impl<E>(ctx, t.condition, o.condition)
                   && equivalent_exec_impl<E>(ctx, t.then_value, o.then_value)
                   && equivalent_exec_impl<E>(ctx, t.else_value, o.else_value);
        },
        [&ctx, &other](const ExecCompoundAssignment& t) -> bool {
            if (!other.holds<ExecCompoundAssignment>()) {
                return false;
            }
            const auto o = other.as<ExecCompoundAssignment>();
            return t.yield_old == o.yield_old && t.op == o.op
                   && equivalent_exec_impl<E>(ctx, t.lhs, o.lhs)
                   && equivalent_exec_impl<E>(ctx, t.rhs, o.rhs);
        },
        [&ctx, &other](const ExecUnary& t) -> bool {
            if (!other.holds<ExecUnary>()) {
                return false;
            }
            const auto o = other.as<ExecUnary>();
            return t.op == o.op && equivalent_exec_impl<E>(ctx, t.operand, o.operand);
        },
        [&ctx, &other](const ExecBuiltinAccess& t) -> bool {
            if (!other.holds<ExecBuiltinAccess>()) {
                return false;
            }
            const auto o = other.as<ExecBuiltinAccess>();
            return t.kind == o.kind && equivalent_exec_impl<E>(ctx, t.from, o.from);
        },
        [&ctx, &other](const ExecMove& t) -> bool {
            if (!other.holds<ExecMove>()) {
                return false;
            }
            const auto o = other.as<ExecMove>();
            return t.moved_def == o.moved_def && t.drop_flag == o.drop_flag
                   && equivalent_exec_impl<E>(ctx, t.exec, o.exec);
        },
    };

    return ctx.exec(eid1).visit(vs);
}

template <equivalence E> size_t hash_exec_impl(const Context& ctx, ExecId eid);

template <equivalence E> size_t hash_list_impl(const Context& ctx, ExecId eid) {
    static constexpr size_t MAX_HASHED = 16; // an array init's len is unbounded
    const Exec& list = ctx.exec(eid);
    size_t h = mix(list.list_len());
    for (size_t i = 0; i < std::min(list.list_len(), MAX_HASHED); ++i) {
        h = transform(h, hash_exec_impl<E>(ctx, list.list_elem(ctx, i)));
    }
    return h;
}

template <equivalence E> size_t hash_exec_impl(const Context& ctx, ExecId eid) {
    // TODO make this good for run-time execs
    auto vs = Ovld{
        [](const ExecBlock&) -> size_t { return mix(1uz); },
        [](const ExecJump&) -> size_t { return mix(3uz); },
        [](const ExecLoop&) -> size_t { return {}; },
        [](const ExecBranch&) -> size_t { return mix(5uz); },
        [](const ExecReturn&) -> size_t { return mix(7uz); },
        [](const ExecPanic&) -> size_t { return mix(9uz); },
        [&ctx](const ExecRange& t) -> size_t {
            if (const auto canon = try_canonical_integral_range(ctx, t); canon.has_value()) {
                return transform(transform(canon->start, canon->last),
                                 mix((canon->empty ? 1uz : 2uz) ^ (canon->is_signed ? 4uz : 8uz)));
            }
            return transform(hash_exec_impl<E>(ctx, t.start),
                             hash_exec_impl<E>(ctx, t.end) ^ mix(t.inclusive ? 1uz : 2uz));
        },
        [&ctx](const ExecYield& t) -> size_t {
            return mix(8uz ^ t.yield_value.has_value()
                           ? hash_exec_impl<E>(ctx, t.yield_value.as_id())
                           : 0);
        },
        [&ctx](const ExecUnionInit& t) -> size_t {
            return mix(t.union_def_id.raw() ^ hash_exec_impl<E>(ctx, t.member_init)
                       ^ t.active_member_idx);
        },
        [&ctx](const ExecVariantInit& t) -> size_t {
            return mix(t.variant_def_id.raw() ^ hash_exec_impl<E>(ctx, t.payload_init)
                       ^ t.active_member_idx);
        },
        [&ctx](const ExecStructInit& t) -> size_t {
            size_t h = t.anonymous ? 0 : t.struct_def_id.raw();
            for (auto eidx = t.member_inits.begin(); eidx != t.member_inits.end(); ++eidx) {
                h = transform(h, hash_exec_impl<E>(ctx, ctx.exec_id(eidx)));
            }
            return h;
        },
        [](const ExecVariable& t) -> size_t { return transform(t.def_id.raw(), t.type_id.raw()); },
        [](const ExecComptConstant& t) -> size_t {
            if constexpr (E == equivalence::implicit) {
                return transform(t.hash_identity(), t.to_size());
            } else {
                return transform(t.value.index(), t.to_size());
            }
        },
        [&](const ExecListLiteral&) -> size_t { return hash_list_impl<E>(ctx, eid); },
        [&](const ExecArrayInit&) -> size_t { return hash_list_impl<E>(ctx, eid); },
        [](const ExecAssignment&) -> size_t { return {}; },
        [](const ExecMemberAccess&) -> size_t { return {}; },
        [](const ExecBinary&) -> size_t { return {}; },
        [](const ExecCast&) -> size_t { return {}; },
        [](const ExecSubscript&) -> size_t { return {}; },
        [](const ExecSlice&) -> size_t { return {}; },
        [](const ExecFnCall&) -> size_t { return {}; },
        [](const ExecBorrow&) -> size_t { return {}; },
        [](const ExecAddrOf&) -> size_t { return {}; },
        [](const ExecDeref&) -> size_t { return {}; },
        [](const ExecMatch&) -> size_t { return {}; },
        [](const ExecMatchBranch&) -> size_t { return {}; },
        [](const ExecTernaryIf&) -> size_t { return {}; },
        [](const ExecCompoundAssignment&) -> size_t { return {}; },
        [](const ExecUnary&) -> size_t { return {}; },
        [](const ExecBuiltinAccess&) -> size_t { return {}; },
        [](const ExecMove&) -> size_t { return {}; },
        [](const ExecFnPtr& t) -> size_t { return mix(t.func_def_id.raw()); },
        [&ctx](const ExecVariantFieldInit& t) -> size_t {
            size_t h = t.variant_field_def_id.raw();
            for (auto eidx = t.member_inits.begin(); eidx != t.member_inits.end(); ++eidx) {
                h = transform(h, hash_exec_impl<E>(ctx, ctx.exec_id(eidx)));
            }
            return h;
        },
    };

    return ctx.exec(eid).visit(vs);
}

} // namespace

bool implicit_equivalent_exec_slice(const Context& ctx, IdSlice<ExecId> s1, IdSlice<ExecId> s2) {
    return equivalent_exec_slice_impl<equivalence::implicit>(ctx, s1, s2);
}

bool equivalent_exec_slice(const Context& ctx, IdSlice<ExecId> s1, IdSlice<ExecId> s2) {
    return equivalent_exec_slice_impl<equivalence::exact>(ctx, s1, s2);
}

bool implicit_equivalent_exec(const Context& ctx, ExecId eid1, ExecId eid2) {
    return equivalent_exec_impl<equivalence::implicit>(ctx, eid1, eid2);
}

bool explicitly_equivalent_exec(const Context& ctx, ExecId eid1, ExecId eid2) {
    return equivalent_exec_impl<equivalence::exact>(ctx, eid1, eid2);
}

size_t hash_exec_with_explicit_equivalence(const Context& ctx, ExecId eid) {
    return hash_exec_impl<equivalence::exact>(ctx, eid);
}

size_t hash_exec_with_implicit_equivalence(const Context& ctx, ExecId eid) {
    return hash_exec_impl<equivalence::implicit>(ctx, eid);
}

static bool possibly_equivalent_list(const Context& ctx, ExecId eid1, ExecId eid2) {
    if (!ctx.exec(eid2).is_list()) {
        return false;
    }
    const auto tid1 = ctx.exec(eid1).list_elem_tid();
    const auto tid2 = ctx.exec(eid2).list_elem_tid();
    // an empty list is typeless as far as we are concerned, so it can be equivalent to any list
    return tid1.empty() || tid2.empty() || ctx.equivalent_type(tid1.as_id(), tid2.as_id());
}

bool possibly_equivalent_exec(const Context& ctx, ExecId eid1, ExecId eid2) {

    if (eid1 == eid2) {
        return true;
    }

    const Exec& e1 = ctx.exec(eid1);
    const Exec& e2 = ctx.exec(eid2);

    auto vs = Ovld{
        [](const ExecBlock&) -> bool { return false; },
        [](const ExecJump&) -> bool { return false; },
        [](const ExecLoop&) -> bool { return false; },
        [](const ExecBranch&) -> bool { return false; },
        [](const ExecReturn&) -> bool { return false; },
        [](const ExecPanic&) -> bool { return false; },
        [&e2, &ctx, eid2](const ExecRange t) -> bool {
            if (e2.holds<ExecConst>()) {
                return possibly_equivalent_exec(ctx, t.start, eid2);
            }
            if (!e2.holds<ExecRange>()) {
                return false;
            }

            return possibly_equivalent_exec(ctx, t.start, e2.as<ExecRange>().start)
                   && possibly_equivalent_exec(ctx, t.end, e2.as<ExecRange>().end);
        },
        [&e2](const ExecUnionInit& t) -> bool {
            if (!e2.holds<ExecUnionInit>()) {
                return false;
            }

            if (t.union_def_id != e2.as<ExecUnionInit>().union_def_id) {
                return false;
            }

            if (t.active_member_idx != e2.as<ExecUnionInit>().active_member_idx) {
                return false;
            }
            return false;
        },
        [&e2](const ExecVariantInit& t) -> bool {
            if (!e2.holds<ExecVariantInit>()) {
                return false;
            }
            if (t.variant_def_id != e2.as<ExecVariantInit>().variant_def_id) {
                return false;
            }

            if (t.active_member_idx != e2.as<ExecVariantInit>().active_member_idx) {
                return false;
            }

            return true;
        },
        [&e2](const ExecStructInit& t) -> bool {
            if (!e2.holds<ExecStructInit>()) {
                return false;
            }

            const auto o = e2.as<ExecStructInit>();

            return t.struct_def_id == o.struct_def_id;
        },
        [](const ExecVariable&) -> bool { return false; },
        [&e2, &ctx, eid1](const ExecComptConstant& t) -> bool {
            if (e2.holds<ExecRange>()) {
                return possibly_equivalent_exec(ctx, eid1, e2.as<ExecRange>().start);
            }
            if (!e2.holds<ExecComptConstant>()) {
                return false;
            }
            const auto o = e2.as<ExecComptConstant>();
            return ((o.is_signed_integral() && o.is_signed_integral())
                    || o.hash_identity() == t.hash_identity());
        },
        [&](const ExecListLiteral&) -> bool { return possibly_equivalent_list(ctx, eid1, eid2); },
        [&](const ExecArrayInit&) -> bool { return possibly_equivalent_list(ctx, eid1, eid2); },
        [&e2](const ExecVariantFieldInit& t) -> bool {
            if (!e2.holds<ExecVariantFieldInit>()) {
                return false;
            }

            const auto o = e2.as<ExecVariantFieldInit>();

            return t.variant_field_def_id == o.variant_field_def_id;
        },
        [&e2, &ctx](const ExecFnPtr& e) -> bool {
            if (!e2.holds<ExecFnPtr>()) {
                return false;
            }
            if (e2.as<ExecFnPtr>().fn_ptr_tid.has_value() != e.fn_ptr_tid.has_value()) {
                return false;
            }
            if (!e2.as<ExecFnPtr>().fn_ptr_tid.has_value() || !e.fn_ptr_tid.has_value()) {
                return false;
            }
            return ctx.equivalent_type(e2.as<ExecFnPtr>().fn_ptr_tid.as_id(), e.fn_ptr_tid.as_id());
        },
        [](const ExecAssignment&) -> bool { return false; },
        [](const ExecMemberAccess&) -> bool { return false; },
        [](const ExecBinary&) -> bool { return false; },
        [](const ExecCast&) -> bool { return false; },
        [](const ExecSubscript&) -> bool { return false; },
        [](const ExecSlice&) -> bool { return false; },
        [](const ExecFnCall&) -> bool { return false; },
        [](const ExecYield&) -> bool { return false; },
        [](const ExecBorrow&) -> bool { return false; },
        [](const ExecAddrOf&) -> bool { return false; },
        [](const ExecDeref&) -> bool { return false; },
        [](const ExecMatch&) -> bool { return false; },
        [](const ExecMatchBranch&) -> bool { return false; },
        [](const ExecTernaryIf&) -> bool { return false; },
        [](const ExecCompoundAssignment&) -> bool { return false; },
        [](const ExecUnary&) -> bool { return false; },
        [](const ExecBuiltinAccess&) -> bool { return false; },
        [](const ExecMove&) -> bool { return false; },
    };

    return e1.visit(vs);
}

template <typename T>
    requires requires { is_any_of_v<ExecReturn, ExecYield>; }
bool definitely_returns_yields_impl(const Context& ctx, ExecId eid) {
    const auto vs = Ovld{
        [](const ExecReturn&) -> bool { return std::same_as<T, ExecReturn>; },
        [&ctx](const ExecBlock& d) -> bool {
            const auto execs = ctx.block(d.block_id).execs;
            // try the last exec
            if (execs.len()) {
                return definitely_returns_yields_impl<T>(ctx, ctx.exec_id(execs.last_elem()));
            }
            return false;
        },
        [&ctx](const ExecBranch& d) -> bool {
            return d.else_block.has_value() && definitely_returns_yields_impl<T>(ctx, d.then_block)
                   && definitely_returns_yields_impl<T>(ctx, d.else_block.as_id());
        },
        [](const ExecYield&) -> bool { return std::same_as<T, ExecYield>; },
        [](const ExecPanic&) -> bool { return true; },
        [](const ExecJump&) -> bool { return {}; },
        [&ctx](const ExecLoop& d) -> bool {
            if constexpr (!std::same_as<T, ExecReturn>) {
                return false;
            }
            if (d.has_break) {
                return false;
            }
            if (d.condition.empty()) {
                return true;
            }
            const Exec& cond = ctx.exec(d.condition.as_id());
            if (!cond.holds<ExecConst>()) {
                return false;
            }
            const auto maybe_bool = cond.as<ExecConst>().try_as<bool>();
            return maybe_bool.has_value() && maybe_bool.value();
        },
        [](const ExecUnionInit&) -> bool { return {}; },
        [](const ExecVariantInit&) -> bool { return {}; },
        [](const ExecStructInit&) -> bool { return {}; },
        [](const ExecVariable&) -> bool { return {}; },
        [](const ExecComptConstant&) -> bool { return {}; },
        [](const ExecListLiteral&) -> bool { return {}; },
        [](const ExecArrayInit&) -> bool { return {}; },
        [](const ExecAssignment&) -> bool { return {}; },
        [](const ExecMemberAccess&) -> bool { return {}; },
        [](const ExecBinary&) -> bool { return {}; },
        [](const ExecCast&) -> bool { return {}; },
        [](const ExecSubscript&) -> bool { return {}; },
        [](const ExecSlice&) -> bool { return {}; },
        [](const ExecFnCall&) -> bool { return {}; },
        [](const ExecBorrow&) -> bool { return {}; },
        [](const ExecAddrOf&) -> bool { return {}; },
        [](const ExecDeref&) -> bool { return {}; },
        [&ctx](const ExecMatch& d) -> bool {
            if constexpr (!std::same_as<T, ExecReturn>) {
                return false;
            }
            for (auto idx = d.branches.begin(); idx != d.branches.end(); ++idx) {
                if (!definitely_returns_yields_impl<T>(ctx, ctx.exec_id(idx))) {
                    return false;
                }
            }
            return d.branches.len() != 0;
        },
        [&ctx](const ExecMatchBranch& d) -> bool {
            return definitely_returns_yields_impl<T>(ctx, d.body);
        },
        [](const ExecTernaryIf&) -> bool { return {}; },
        [](const ExecFnPtr&) -> bool { return {}; },
        [](const ExecVariantFieldInit&) -> bool { return {}; },
        [](const ExecRange&) -> bool { return {}; },
        [](const ExecCompoundAssignment&) -> bool { return {}; },
        [](const ExecUnary&) -> bool { return {}; },
        [](const ExecBuiltinAccess&) -> bool { return {}; },
        [](const ExecMove&) -> bool { return {}; },
    };

    return ctx.exec(eid).visit(vs);
}
bool definitely_returns(const Context& ctx, ExecId eid) {
    return definitely_returns_yields_impl<ExecReturn>(ctx, eid);
}
bool definitely_yields(const Context& ctx, ExecId eid) {
    return definitely_returns_yields_impl<ExecYield>(ctx, eid);
}

template <bool count_yields> static bool definitely_diverges_impl(const Context& ctx, ExecId eid) {
    const auto vs = Ovld{
        [](const ExecReturn&) -> bool { return true; },
        [](const ExecJump&) -> bool { return true; },
        [](const ExecYield&) -> bool { return count_yields; },
        [](const ExecPanic&) -> bool { return true; },
        [&ctx](const ExecBlock& d) -> bool {
            for (const auto eidx : ctx.block(d.block_id).execs) {
                if (definitely_diverges_impl<count_yields>(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            return false;
        },
        [&ctx](const ExecBranch& d) -> bool {
            return d.else_block.has_value()
                   && definitely_diverges_impl<count_yields>(ctx, d.then_block)
                   && definitely_diverges_impl<count_yields>(ctx, d.else_block.as_id());
        },
        [&ctx](const ExecLoop& d) -> bool {
            if (d.has_break) {
                return false;
            }
            if (d.condition.empty()) {
                return true;
            }
            const Exec& cond = ctx.exec(d.condition.as_id());
            if (!cond.holds<ExecConst>()) {
                return false;
            }
            const auto maybe_bool = cond.as<ExecConst>().try_as<bool>();
            return maybe_bool.has_value() && maybe_bool.value();
        },
        [&ctx](const ExecMatch& d) -> bool {
            for (const auto eidx : d.branches) {
                if (!definitely_diverges_impl<false>(ctx, ctx.exec_id(eidx))) {
                    return false;
                }
            }
            return d.branches.len() != 0;
        },
        [&ctx](const ExecMatchBranch& d) -> bool {
            return definitely_diverges_impl<count_yields>(ctx, d.body);
        },
        [](const ExecUnionInit&) -> bool { return {}; },
        [](const ExecVariantInit&) -> bool { return {}; },
        [](const ExecStructInit&) -> bool { return {}; },
        [](const ExecVariable&) -> bool { return {}; },
        [](const ExecComptConstant&) -> bool { return {}; },
        [](const ExecListLiteral&) -> bool { return {}; },
        [](const ExecArrayInit&) -> bool { return {}; },
        [](const ExecAssignment&) -> bool { return {}; },
        [](const ExecMemberAccess&) -> bool { return {}; },
        [](const ExecBinary&) -> bool { return {}; },
        [](const ExecCast&) -> bool { return {}; },
        [](const ExecSubscript&) -> bool { return {}; },
        [](const ExecSlice&) -> bool { return {}; },
        [](const ExecFnCall&) -> bool { return {}; },
        [](const ExecBorrow&) -> bool { return {}; },
        [](const ExecAddrOf&) -> bool { return {}; },
        [](const ExecDeref&) -> bool { return {}; },
        [](const ExecTernaryIf&) -> bool { return {}; },
        [](const ExecFnPtr&) -> bool { return {}; },
        [](const ExecVariantFieldInit&) -> bool { return {}; },
        [](const ExecRange&) -> bool { return {}; },
        [](const ExecCompoundAssignment&) -> bool { return {}; },
        [](const ExecUnary&) -> bool { return {}; },
        [](const ExecBuiltinAccess&) -> bool { return {}; },
        [](const ExecMove&) -> bool { return {}; },
    };
    return ctx.exec(eid).visit(vs);
}

bool definitely_diverges(const Context& ctx, ExecId eid) {
    return definitely_diverges_impl<true>(ctx, eid);
}

enum class effect : uint8_t {
    // doesn't mutate state
    purity,
    // used (does something, not just a "value")
    used,
};

template <effect E> static bool may_have_side_effects_impl(const Context& ctx, ExecId eid) {
    const auto vs = Ovld{
        [&ctx](const ExecBlock& d) -> bool {
            const Block bl = ctx.block(d.block_id);
            for (const auto eidx : bl.execs) {
                const ExecId eid = ctx.exec_id(eidx);
                if (may_have_side_effects_impl<E>(ctx, eid)) {
                    return true;
                }
            }
            return false;
        },
        [&ctx](const ExecBranch& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.condition)
                   || may_have_side_effects_impl<E>(ctx, d.then_block)
                   || (d.else_block.has_value()
                       && may_have_side_effects_impl<E>(ctx, d.else_block.as_id()));
        },
        [&ctx](const ExecLoop& d) -> bool {
            return (d.condition.has_value()
                    && may_have_side_effects_impl<E>(ctx, d.condition.as_id()))
                   || (d.update.has_value() && may_have_side_effects_impl<E>(ctx, d.update.as_id()))
                   || may_have_side_effects_impl<E>(ctx, d.body);
        },
        [&ctx](const ExecReturn& d) -> bool {
            if constexpr (E == effect::used) {
                return true;
            } else {
                return d.return_value.has_value()
                       && may_have_side_effects_impl<E>(ctx, d.return_value.as_id());
            }
        },
        [&ctx](const ExecYield& d) -> bool {
            return d.yield_value.has_value()
                   && may_have_side_effects_impl<E>(ctx, d.yield_value.as_id());
        },
        [](const ExecPanic&) -> bool { return true; },
        [&ctx](const ExecJump& d) -> bool {
            if (d.spot == jump_spot::start) {
                return may_have_side_effects_impl<E>(ctx, d.block);
            }
            return true;
        },
        [&ctx](const ExecUnionInit& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.member_init);
        },
        [&ctx](const ExecVariantInit& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.payload_init);
        },
        [&ctx](const ExecStructInit& d) -> bool {
            for (const auto eidx : d.member_inits) {
                if (may_have_side_effects_impl<E>(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            return false;
        },
        [](const ExecAssignment&) -> bool { return true; },
        [&ctx](const ExecBinary& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.lhs)
                   || may_have_side_effects_impl<E>(ctx, d.rhs);
        },
        [&ctx](const ExecCast& d) -> bool { return may_have_side_effects_impl<E>(ctx, d.exec); },
        [&ctx](const ExecSubscript& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.base)
                   || may_have_side_effects_impl<E>(ctx, d.index);
        },
        [&ctx](const ExecSlice& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.base)
                   || (d.range.has_value() && may_have_side_effects_impl<E>(ctx, d.range.as_id()));
        },
        [](const ExecFnCall&) -> bool {
            return true;
            /*
            if (may_have_side_effects(ctx, d.callee)) {
                return true;
            }
            for (const auto eidx : d.args) {
                if (may_have_side_effects(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            // TODO record function purity and check here
            // if callee is compt known and known to be pure, return false here
            return false;
            // else return true
            */
        },
        [&ctx](const ExecMatch& d) -> bool {
            if (may_have_side_effects_impl<E>(ctx, d.scrutinee)) {
                return true;
            }
            for (const auto eidx : d.branches) {
                if (may_have_side_effects_impl<E>(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            return false;
        },
        [&ctx](const ExecMatchBranch& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.body);
        },
        [&ctx](const ExecTernaryIf& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.condition)
                   || may_have_side_effects_impl<E>(ctx, d.then_value)
                   || may_have_side_effects_impl<E>(ctx, d.else_value);
        },
        [](const ExecCompoundAssignment&) -> bool { return true; },
        [&ctx](const ExecArrayInit& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.elem);
        },
        [&ctx](const ExecListLiteral& d) -> bool {
            for (const auto eidx : d.elems) {
                if (may_have_side_effects_impl<E>(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            return false;
        },
        [&ctx](const ExecVariantFieldInit& d) -> bool {
            for (const auto eidx : d.member_inits) {
                if (may_have_side_effects_impl<E>(ctx, ctx.exec_id(eidx))) {
                    return true;
                }
            }
            return false;
        },
        [&ctx](const ExecRange& d) -> bool {
            return may_have_side_effects_impl<E>(ctx, d.start)
                   || may_have_side_effects_impl<E>(ctx, d.end);
        },
        [](const ExecFnPtr&) -> bool { return {}; },
        [](const ExecBorrow&) -> bool { return {}; },
        [](const ExecAddrOf&) -> bool { return {}; },
        [](const ExecDeref&) -> bool { return {}; },
        [](const ExecVariable&) -> bool { return {}; },
        [](const ExecComptConstant&) -> bool { return {}; },
        [](const ExecMemberAccess&) -> bool { return {}; },
        [](const ExecUnary&) -> bool { return {}; },
        [](const ExecBuiltinAccess&) -> bool { return {}; },
        [&ctx](const ExecMove& d) -> bool { return may_have_side_effects_impl<E>(ctx, d.exec); },
    };
    return ctx.exec(eid).visit(vs);
}

bool exec_result_is_used(const Context& ctx, ExecId eid) {
    return may_have_side_effects_impl<effect::used>(ctx, eid);
}

bool exec_may_have_side_effects(const Context& ctx, ExecId eid) {
    return may_have_side_effects_impl<effect::purity>(ctx, eid);
}

} // namespace hir
