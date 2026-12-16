//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_HIR_ID_MAP_HPP
#define BEARC_COMPILER_HIR_ID_MAP_HPP

#include "compiler/hir/indexing.hpp"
#include <concepts>
#include <type_traits>

namespace hir {

/// a key/value pair handed out when iterating an `IdMap`
template <IsId K, IsId V> class IdMapEntry {
    K key_;
    V val_;

  public:
    IdMapEntry(K key, V val) : key_(key), val_(val) {}
    K key() const noexcept { return key_; }
    V val() const noexcept { return val_; }
};

/// calls `f(e)` and returns whether to keep iterating, which is always unless `f` returns false
template <class F, class E> bool call_for_entry(F& f, E e) {
    if constexpr (std::is_same_v<std::invoke_result_t<F&, E>, bool>) {
        return f(e);
    } else {
        f(e);
        return true;
    }
}

/// a map from Ids to Ids, i.e. `IdHashMap`, `InlineIdMap`, and `BackedInlineIdMap`
/// - `insert` overwrites on duplicate, `remove` returns whether the key was found
/// - `for_each` calls `f(Entry)` for each entry, stopping early if `f` returns false
template <typename M>
concept IdMap = IsId<typename M::key_type> && IsId<typename M::mapped_type>
                && std::same_as<typename M::Entry,
                                IdMapEntry<typename M::key_type, typename M::mapped_type>>
                && requires(M& m, const M& cm, M::key_type k, M::mapped_type v,
                            void (*f)(typename M::Entry), bool (*until)(typename M::Entry)) {
                       m.insert(k, v);
                       { m.remove(k) } -> std::same_as<bool>;
                       { cm.at(k) } -> std::same_as<OptId<typename M::mapped_type>>;
                       { cm.contains(k) } -> std::same_as<bool>;
                       { cm.size() } -> std::same_as<HirSize>;
                       cm.for_each(f);
                       cm.for_each(until);
                   };

} // namespace hir

#endif // !BEARC_COMPILER_HIR_ID_MAP_HPP
