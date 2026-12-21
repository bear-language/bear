//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_SPAN_INDEX_HPP
#define COMPILER_HIR_SPAN_INDEX_HPP

#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "llvm/ADT/DenseMap.h"
#include <algorithm>
#include <functional>
#include <ranges>
#include <tuple>
#include <vector>

namespace hir {

/// by start, and for equal starts, outer (longer) spans first
[[nodiscard]] inline bool span_order(Span a, Span b) {
    return a.start != b.start ? a.start < b.start : a.len > b.len;
}

/// of a same-file range sorted by span_order, the innermost element containing span (or end)
template <std::ranges::random_access_range R, typename Proj>
[[nodiscard]] auto innermost_containing(R& sorted, Span span, Proj proj) {
    // of the spans starting at or before this one, the innermost container is the one that starts
    // last, and scanning backwards only passes over siblings that already ended
    auto it = std::ranges::upper_bound(
        sorted, span.start, {}, [&](const auto& elem) { return std::invoke(proj, elem).start; });
    while (it != std::ranges::begin(sorted)) {
        --it;
        if (span.within_same_file_contained_in(std::invoke(proj, *it))) {
            return it;
        }
    }
    return std::ranges::end(sorted);
}

/// a def's resolution, a compt evaluation, etc.
struct SpanSolve {
    HirSize id{};
    /// of (something within) a generic instance, so what it emplaces depends on generic args
    bool instance{};
    /// a compt evaluation (compt fn call, `for compt` iteration, etc.)
    bool compt{};
};

template <IsId I> struct SpanIndexEntry {
    Span span;
    /// the first id emplaced at this span
    I id;
    /// a later compt evaluation emplaced here again
    bool compt_dirty{};
    /// a generic instance emplaced here
    bool generic_dirty{};
    /// the solve that emplaced id
    HirSize solve{};

    /// id is only one of the values solved here
    [[nodiscard]] bool dirty() const { return compt_dirty || generic_dirty; }
};

/// one entry per distinct source span, so its size doesn't grow with instances or compt evals
template <IsId I> class SpanIndex {
  public:
    void record(Span span, I id, SpanSolve solve) {
        if (span.is_generated()) {
            return;
        }
        const auto [it, inserted] = entry_idxs.try_emplace(
            std::tuple{span.file_id.raw(), span.start, span.len}, entries.size());
        if (inserted) {
            entries.push_back(SpanIndexEntry<I>{
                .span = span, .id = id, .generic_dirty = solve.instance, .solve = solve.id});
            sorted_by_file.clear();
            return;
        }
        SpanIndexEntry<I>& entry = entries[it->second];
        if (entry.solve != solve.id) {
            (solve.compt ? entry.compt_dirty : entry.generic_dirty) = true;
        }
    }

    /// the entry with the innermost span containing span, nullptr if there's none
    [[nodiscard]] const SpanIndexEntry<I>* innermost(Span span) {
        const auto [it, inserted] = sorted_by_file.try_emplace(span.file_id.raw());
        std::vector<HirSize>& sorted = it->second;
        if (inserted) {
            for (HirSize i = 0; i < entries.size(); ++i) {
                if (entries[i].span.file_id == span.file_id) {
                    sorted.push_back(i);
                }
            }
            std::ranges::sort(sorted, span_order, [this](HirSize i) { return entries[i].span; });
        }
        const auto found
            = innermost_containing(sorted, span, [this](HirSize i) { return entries[i].span; });
        return found == sorted.end() ? nullptr : &entries[*found];
    }

  private:
    llvm::DenseMap<std::tuple<HirId, HirSize, HirSize>, HirSize> entry_idxs;
    std::vector<SpanIndexEntry<I>> entries;
    /// lazily built idxs into entries, per file and sorted by span_order
    llvm::DenseMap<HirId, std::vector<HirSize>> sorted_by_file;
};

} // namespace hir

#endif // !COMPILER_HIR_SPAN_INDEX_HPP
