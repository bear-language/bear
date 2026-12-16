//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_HIR_INLINE_ID_MAP_HPP
#define BEARC_COMPILER_HIR_INLINE_ID_MAP_HPP

#include "compiler/hir/id_hash_map.hpp"
#include "compiler/hir/id_map.hpp"
#include "compiler/hir/indexing.hpp"
#include "utils/data_arena.hpp"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace hir {

/// BUFFER_SIZE defaults to one cache line of entries if nothing is passed (the 0 is just a
/// placeholder)
/// - the inline buffer and the hash map share storage, since only one is ever in use
template <IsId K, IsId V, size_t BUFFER_SIZE = 0> class InlineIdMap {
    using Pair = std::pair<K, V>;

    static constexpr std::size_t MAX_PAIRS = (BUFFER_SIZE == 0) ? 64 / sizeof(Pair) : BUFFER_SIZE;
    static constexpr std::size_t HASH_MAP_STARTING_SIZE = MAX_PAIRS * 4;
    /// `count` once the hash map is in use
    static constexpr uint32_t SPILLED = UINT32_MAX;

    static_assert(MAX_PAIRS > 0, "Pair is too large for the inline buffer");
    static_assert(MAX_PAIRS < SPILLED);
    // neither member of `Storage` needs destructing
    static_assert(std::is_trivially_destructible_v<Pair>);
    static_assert(std::is_trivially_destructible_v<IdHashMap<K, V>>);

    union Storage {
        Pair pairs[MAX_PAIRS];
        IdHashMap<K, V> map;
        Storage() {}
        ~Storage() {}
    };

    DataArena& arena;
    /// pairs in use, or `SPILLED`
    uint32_t count = 0;
    Storage storage;

    [[nodiscard]] bool hash_map_is_active() const { return count == SPILLED; }

    void spill() {
        Pair moved[MAX_PAIRS];
        std::copy_n(storage.pairs, count, moved);
        const uint32_t moved_count = count;
        std::construct_at(&storage.map, arena, HASH_MAP_STARTING_SIZE);
        count = SPILLED;
        for (uint32_t i = 0; i < moved_count; i++) {
            storage.map.insert(moved[i].first, moved[i].second);
        }
    }

  public:
    using key_type = K;
    using mapped_type = V;
    using Entry = IdMapEntry<K, V>;

    /// if `expected_size` is more than the hash map would start w/ when spilling, the hash map is
    /// used from the start
    explicit InlineIdMap(DataArena& arena, size_t expected_size = 0) : arena{arena} {
        if (expected_size > HASH_MAP_STARTING_SIZE) {
            std::construct_at(&storage.map, arena, expected_size);
            count = SPILLED;
        }
    }
    InlineIdMap(const InlineIdMap&) = delete;
    InlineIdMap& operator=(const InlineIdMap&) = delete;
    InlineIdMap(InlineIdMap&&) = delete;
    InlineIdMap& operator=(InlineIdMap&&) = delete;
    ~InlineIdMap() = default;

    /// overwrites on duplicate
    void insert(K key, V value) {
        if constexpr (is_opt_tomb_id_v<V>) {
            if (value.empty()) {
                remove(key);
                return;
            }
        } else {
            assert(value.raw() != HIR_ID_TOMB && "use `OptTombId` values to store tombs");
        }
        if (!hash_map_is_active()) {
            for (uint32_t i = 0; i < count; i++) {
                if (storage.pairs[i].first == key) {
                    storage.pairs[i].second = value;
                    return;
                }
            }
            if (count < MAX_PAIRS) {
                std::construct_at(&storage.pairs[count++], key, value);
                return;
            }
            spill();
        }
        storage.map.insert(key, value);
    }

    /// returns false if key is not found
    bool remove(K key) {
        if (hash_map_is_active()) {
            return storage.map.remove(key);
        }
        for (uint32_t i = 0; i < count; i++) {
            if (storage.pairs[i].first == key) {
                // keep insertion order for iteration
                std::copy(storage.pairs + i + 1, storage.pairs + count, storage.pairs + i);
                count--;
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] IdMapLookup<V> at(K key) const {
        if (hash_map_is_active()) {
            return storage.map.at(key);
        }
        for (uint32_t i = 0; i < count; i++) {
            if (storage.pairs[i].first == key) {
                return storage.pairs[i].second;
            }
        }
        return {};
    }

    [[nodiscard]] bool contains(K key) const { return at(key).has_value(); }

    [[nodiscard]] HirSize size() const {
        return hash_map_is_active() ? storage.map.size() : static_cast<HirSize>(count);
    }

    /// calls `f(Entry)` for each entry, stopping early if `f` returns false
    template <class F> void for_each(F&& f) const {
        if (hash_map_is_active()) {
            storage.map.for_each(f);
            return;
        }
        for (uint32_t i = 0; i < count; i++) {
            if (!call_for_entry(f, Entry{storage.pairs[i].first, storage.pairs[i].second})) {
                return;
            }
        }
    }
};

/// like `InlineIdMap`, but owns a lazily initialized `DataArena` for when it spills. BUFFER_SIZE
/// defaults to one cache line of entries if nothing is passed (the 0 is just a placeholder)
template <IsId K, IsId V, size_t BUFFER_SIZE = 0> class BackedInlineIdMap {
    using Pair = std::pair<K, V>;

    static constexpr std::size_t MAX_PAIRS = (BUFFER_SIZE == 0) ? 64 / sizeof(Pair) : BUFFER_SIZE;
    static constexpr std::size_t HASH_MAP_STARTING_SIZE = MAX_PAIRS * 4;
    static constexpr std::size_t DATA_ARENA_STARTING_SIZE
        = HASH_MAP_STARTING_SIZE * sizeof(Pair) * 16;

    static_assert(MAX_PAIRS > 0, "Pair is too large for the inline buffer");

    llvm::SmallVector<Pair, MAX_PAIRS> pairs{};
    /// boxed so its address survives moves
    std::unique_ptr<DataArena> maybe_data_arena;
    std::optional<IdHashMap<K, V>> maybe_map;

    [[nodiscard]] bool hash_map_is_active() const { return maybe_map.has_value(); }

    void check_to_init_hash_map() {
        if (hash_map_is_active() || pairs.size() < MAX_PAIRS) {
            return;
        }
        maybe_data_arena = std::make_unique<DataArena>(DATA_ARENA_STARTING_SIZE);
        maybe_map.emplace(*maybe_data_arena, HASH_MAP_STARTING_SIZE);

        for (const auto& [k, v] : pairs) {
            maybe_map->insert(k, v);
        }
        pairs.clear();
    }

  public:
    using key_type = K;
    using mapped_type = V;
    using Entry = IdMapEntry<K, V>;

    BackedInlineIdMap() = default;
    BackedInlineIdMap(const BackedInlineIdMap&) = delete;
    BackedInlineIdMap& operator=(const BackedInlineIdMap&) = delete;
    BackedInlineIdMap(BackedInlineIdMap&& other) noexcept
        : pairs{std::move(other.pairs)}, maybe_data_arena{std::move(other.maybe_data_arena)},
          maybe_map{std::move(other.maybe_map)} {
        other.maybe_map.reset();
    }
    BackedInlineIdMap& operator=(BackedInlineIdMap&&) = delete;
    ~BackedInlineIdMap() = default;

    /// overwrites on duplicate
    void insert(K key, V value) {
        if constexpr (is_opt_tomb_id_v<V>) {
            if (value.empty()) {
                remove(key);
                return;
            }
        } else {
            assert(value.raw() != HIR_ID_TOMB && "use `OptTombId` values to store tombs");
        }
        if (!hash_map_is_active()) {
            for (auto& [k, v] : pairs) {
                if (k == key) {
                    v = value;
                    return;
                }
            }
        }

        check_to_init_hash_map();
        if (hash_map_is_active()) {
            maybe_map->insert(key, value);
        } else {
            pairs.emplace_back(key, value);
        }
    }

    /// returns false if key is not found
    bool remove(K key) {
        if (hash_map_is_active()) {
            return maybe_map->remove(key);
        }
        const auto it = llvm::find_if(pairs, [key](const Pair& p) { return p.first == key; });
        if (it == pairs.end()) {
            return false;
        }
        pairs.erase(it); // keep insertion order for iteration
        return true;
    }

    [[nodiscard]] IdMapLookup<V> at(K key) const {
        if (hash_map_is_active()) {
            return maybe_map->at(key);
        }
        for (const auto& [k, v] : pairs) {
            if (k == key) {
                return v;
            }
        }
        return {};
    }

    [[nodiscard]] bool contains(K key) const { return at(key).has_value(); }

    [[nodiscard]] HirSize size() const {
        return hash_map_is_active() ? maybe_map->size() : static_cast<HirSize>(pairs.size());
    }

    /// calls `f(Entry)` for each entry, stopping early if `f` returns false
    template <class F> void for_each(F&& f) const {
        if (hash_map_is_active()) {
            maybe_map->for_each(f);
            return;
        }
        for (const auto& [k, v] : pairs) {
            if (!call_for_entry(f, Entry{k, v})) {
                return;
            }
        }
    }
};

static_assert(IdMap<InlineIdMap<DefId, DefId>>);
static_assert(IdMap<BackedInlineIdMap<DefId, DefId>>);
static_assert(IdMap<InlineIdMap<DefId, OptTombId<DefId>>>);
static_assert(IdMap<BackedInlineIdMap<DefId, OptTombId<DefId>>>);

} // namespace hir

#endif // !BEARC_COMPILER_HIR_INLINE_ID_MAP_HPP
