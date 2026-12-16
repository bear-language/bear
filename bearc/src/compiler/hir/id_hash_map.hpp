//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_ID_MAP_HPP
#define COMPILER_HIR_ID_MAP_HPP

#include "compiler/hir/id_map.hpp"
#include "compiler/hir/indexing.hpp"
#include "utils/data_arena.hpp"
#include <algorithm>
#include <assert.h>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
namespace hir {

/// a hashmap optimized for Id storage, based on an internal arena that is not owned
/// - similar to llvm::DenseMap w/ flat addressing
template <hir::IsId K, hir::IsId V>
// should be the case given the constraints of hir::Id concept, but
// just be extra sure since this will otherwise implode
    requires(sizeof(K) == 4 && sizeof(V) == 4)
class IdHashMap {
    struct Slot {
        uint32_t key;
        uint32_t val;
    };

    static constexpr uint32_t EMPTY = HIR_ID_NONE;
    static constexpr uint32_t MIN_CAPACITY = 4;

    DataArena& arena;
    Slot* slots;
    uint32_t mask;
    uint32_t count = 0;
    /// 64 - log2(capacity), for fibonacci hashing
    uint32_t shift;

    [[nodiscard]] uint32_t capacity() const { return mask + 1; }

    [[nodiscard]] uint32_t home_of(uint32_t key) const {
        return static_cast<uint32_t>((static_cast<uint64_t>(key) * 0x9E3779B97F4A7C15ULL) >> shift);
    }

    void allocate(uint32_t cap) {
        slots = arena.alloc_as<Slot*>(sizeof(Slot) * cap);
        std::fill_n(slots, cap, Slot{.key = EMPTY, .val = 0});
        mask = cap - 1;
        shift = 64 - std::countr_zero(cap);
    }

    /// smallest power of two capacity that holds `expected` entries under the max load (3/4)
    static uint32_t capacity_for(size_t expected) {
        const size_t needed = std::max<size_t>(expected + (expected / 3) + 1, MIN_CAPACITY);
        return std::bit_ceil(static_cast<uint32_t>(needed));
    }

    /// index of `key`'s slot, or of the empty slot ending its probe run
    [[nodiscard]] uint32_t find_slot(uint32_t key) const {
        uint32_t i = home_of(key);
        while (slots[i].key != key && slots[i].key != EMPTY) {
            i = (i + 1) & mask;
        }
        return i;
    }

    void grow() {
        const Slot* old = slots;
        const uint32_t old_cap = capacity();
        allocate(old_cap * 2);
        for (uint32_t i = 0; i < old_cap; i++) {
            if (old[i].key != EMPTY) {
                slots[find_slot(old[i].key)] = old[i];
            }
        }
    }

  public:
    using key_type = K;
    using mapped_type = V;
    using Entry = IdMapEntry<K, V>;

    IdHashMap(const IdHashMap&) = delete;
    IdHashMap(IdHashMap&&) = default;
    IdHashMap& operator=(const IdHashMap&) = delete;
    IdHashMap& operator=(IdHashMap&&) = default;
    /// `capacity` is the expected number of entries
    IdHashMap(DataArena& arena, size_t capacity) : arena(arena) {
        allocate(capacity_for(capacity));
    }

    /// overwrites on duplicate
    void insert(K key, V value) {
        assert((key.raw() != HIR_ID_NONE) && "tried to insert a key with value HIR_ID_NONE");
        if constexpr (is_opt_tomb_id_v<V>) {
            if (value.empty()) {
                remove(key);
                return;
            }
        } else {
            assert(value.raw() != HIR_ID_TOMB && "use `OptTombId` values to store tombs");
        }
        uint32_t i = find_slot(key.raw());
        if (slots[i].key == EMPTY) {
            // keep load <= 3/4
            if ((count + 1) * 4 > capacity() * 3) {
                grow();
                i = find_slot(key.raw());
            }
            count++;
        }
        slots[i] = Slot{.key = key.raw(), .val = value.raw()};
    }

    /// returns false if key is not found
    bool remove(K key) {
        uint32_t i = find_slot(key.raw());
        if (slots[i].key == EMPTY) {
            return false;
        }
        // backward shift: pull later entries of the run into the hole if their home allows it
        uint32_t j = i;
        while (true) {
            j = (j + 1) & mask;
            if (slots[j].key == EMPTY) {
                break;
            }
            const uint32_t home = home_of(slots[j].key);
            // the entry at j can move to i only if its home isn't cyclically in (i, j]
            const bool home_in_between
                = (i <= j) ? (i < home && home <= j) : (i < home || home <= j);
            if (!home_in_between) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i].key = EMPTY;
        count--;
        return true;
    }

    /// returns an optional id by value
    [[nodiscard]] IdMapLookup<V> at(K key) const {
        const Slot& slot = slots[find_slot(key.raw())];
        if (slot.key == EMPTY) {
            return {};
        }
        return id_from_raw<V>(slot.val);
    }
    [[nodiscard]] HirSize size() const noexcept { return count; }
    [[nodiscard]] bool contains(K key) const {
        if constexpr (is_opt_tomb_id_v<V>) {
            return at(key).has_value();
        } else {
            return slots[find_slot(key.raw())].key != EMPTY;
        }
    }

    struct Iter {
        using iterator_category = std::forward_iterator_tag;

        Iter(const Slot* curr, const Slot* end) noexcept : curr{curr}, end{end} { skip_empty(); }

        Entry operator*() const noexcept {
            return Entry{K{curr->key}, id_from_raw<V>(curr->val)};
        }

        Iter& operator++() noexcept {
            ++curr;
            skip_empty();
            return *this;
        }

        Iter operator++(int) noexcept {
            Iter tmp = *this;
            ++(*this);
            return tmp;
        }

        friend bool operator==(const Iter& a, const Iter& b) noexcept { return a.curr == b.curr; }
        friend bool operator!=(const Iter& a, const Iter& b) noexcept { return !(a == b); }

      private:
        const Slot* curr;
        const Slot* end;

        void skip_empty() noexcept {
            while (curr != end && curr->key == EMPTY) {
                ++curr;
            }
        }
    };
    Iter iter() const { return begin(); }
    Iter begin() const noexcept { return Iter{slots, slots + capacity()}; }
    Iter end() const noexcept { return Iter{slots + capacity(), slots + capacity()}; }

    /// calls `f(Entry)` for each entry, stopping early if `f` returns false
    template <class F> void for_each(F&& f) const {
        for (const Entry e : *this) {
            if (!call_for_entry(f, e)) {
                return;
            }
        }
    }
};

static_assert(IdMap<IdHashMap<DefId, DefId>>);
static_assert(IdMap<IdHashMap<DefId, OptTombId<DefId>>>);

} // namespace hir

#endif // !COMPILER_HIR_ID_MAP_HPP
