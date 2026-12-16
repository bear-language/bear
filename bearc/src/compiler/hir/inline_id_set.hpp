//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_HIR_INLINE_ID_SET_HPP
#define BEARC_COMPILER_HIR_INLINE_ID_SET_HPP

#include "compiler/hir/id_set.hpp"
#include "compiler/hir/indexing.hpp"
#include "utils/data_arena.hpp"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <cstddef>
#include <optional>

namespace hir {

/// BUFFER_SIZE defaults to one cache line of elements if nothing is passed (the 0 is just a
/// placeholder)
template <IsId T, size_t BUFFER_SIZE = 0> class InlineIdSet {
    static constexpr std::size_t MAX_ELEMS = (BUFFER_SIZE == 0) ? 64 / sizeof(T) : BUFFER_SIZE;
    static constexpr std::size_t SET_STARTING_SIZE = MAX_ELEMS * 4;

    static_assert(MAX_ELEMS > 0, "T is too large for the inline buffer");

    llvm::SmallVector<T, MAX_ELEMS> elems{};
    DataArena& arena;
    std::optional<IdSet<T>> maybe_set;

    [[nodiscard]] bool set_is_active() const { return maybe_set.has_value(); }

    void check_to_init_set() {
        if (set_is_active() || elems.size() < MAX_ELEMS) {
            return;
        }
        maybe_set.emplace(arena, SET_STARTING_SIZE);

        for (const T elt : elems) {
            maybe_set->insert(elt);
        }
        elems.clear();
    }

  public:
    explicit InlineIdSet(DataArena& arena) : arena{arena} {}
    InlineIdSet(const InlineIdSet&) = delete;
    InlineIdSet& operator=(const InlineIdSet&) = delete;
    InlineIdSet(InlineIdSet&&) = delete;
    InlineIdSet& operator=(InlineIdSet&&) = delete;
    ~InlineIdSet() = default;

    /// returns true if the set already contained the value
    bool insert(T elt) {
        if (contains(elt)) {
            return true;
        }
        check_to_init_set();
        if (set_is_active()) {
            maybe_set->insert(elt);
        } else {
            elems.push_back(elt);
        }
        return false;
    }

    [[nodiscard]] bool contains(T elt) const {
        return set_is_active() ? maybe_set->contains(elt) : llvm::is_contained(elems, elt);
    }

    [[nodiscard]] HirSize size() const {
        return set_is_active() ? maybe_set->size() : static_cast<HirSize>(elems.size());
    }
};

/// like `InlineIdSet`, but owns a lazily initialized `DataArena` for when it spills (like
/// `InlineIdMap`). BUFFER_SIZE defaults to one cache line of elements if nothing is passed (the 0
/// is just a placeholder)
template <IsId T, size_t BUFFER_SIZE = 0> class BackedInlineIdSet {
    static constexpr std::size_t MAX_ELEMS = (BUFFER_SIZE == 0) ? 64 / sizeof(T) : BUFFER_SIZE;
    static constexpr std::size_t SET_STARTING_SIZE = MAX_ELEMS * 4;
    static constexpr std::size_t DATA_ARENA_STARTING_SIZE = SET_STARTING_SIZE * sizeof(T) * 16;

    static_assert(MAX_ELEMS > 0, "T is too large for the inline buffer");

    llvm::SmallVector<T, MAX_ELEMS> elems{};
    std::optional<DataArena> maybe_data_arena;
    std::optional<IdSet<T>> maybe_set;

    [[nodiscard]] bool set_is_active() const { return maybe_set.has_value(); }

    void check_to_init_set() {
        if (set_is_active() || elems.size() < MAX_ELEMS) {
            return;
        }
        maybe_data_arena.emplace(DATA_ARENA_STARTING_SIZE);
        maybe_set.emplace(*maybe_data_arena, SET_STARTING_SIZE);

        for (const T elt : elems) {
            maybe_set->insert(elt);
        }
        elems.clear();
    }

  public:
    BackedInlineIdSet() = default;
    BackedInlineIdSet(const BackedInlineIdSet&) = delete;
    BackedInlineIdSet& operator=(const BackedInlineIdSet&) = delete;
    BackedInlineIdSet(BackedInlineIdSet&&) = delete;
    BackedInlineIdSet& operator=(BackedInlineIdSet&&) = delete;
    ~BackedInlineIdSet() = default;

    /// returns true if the set already contained the value
    bool insert(T elt) {
        if (contains(elt)) {
            return true;
        }
        check_to_init_set();
        if (set_is_active()) {
            maybe_set->insert(elt);
        } else {
            elems.push_back(elt);
        }
        return false;
    }

    [[nodiscard]] bool contains(T elt) const {
        return set_is_active() ? maybe_set->contains(elt) : llvm::is_contained(elems, elt);
    }

    [[nodiscard]] HirSize size() const {
        return set_is_active() ? maybe_set->size() : static_cast<HirSize>(elems.size());
    }
};

} // namespace hir

#endif // !BEARC_COMPILER_HIR_INLINE_ID_SET_HPP
