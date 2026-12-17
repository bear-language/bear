//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_SYMBOL_HASH_MAP_HPP
#define COMPILER_HIR_SYMBOL_HASH_MAP_HPP

#include "compiler/hir/indexing.hpp"
#include "utils/data_arena.hpp"
#include "utils/strimap.h"
#include <cstring>
#include <string_view>

namespace hir {

/// maps std::string_view keys to SymbolIds (keys must outlive the map)
class SymbolHashMap {
    struct Entry {
        std::string_view key;
        SymbolId val;
        Entry* next;
    };
    static constexpr size_t DEFAULT_CAP = 0x800;
    static constexpr size_t GROWTH_FACTOR = 2;

    DataArena& arena;
    Entry** buckets;
    size_t count{0};
    size_t capacity;

    static Entry** alloc_buckets(DataArena& arena, size_t cap) {
        Entry** buckets = arena.alloc_as<Entry**>(cap * sizeof(Entry*));
        memset(static_cast<void*>(buckets), 0, cap * sizeof(Entry*));
        return buckets;
    }

    void rehash(size_t new_capacity) {
        Entry** new_buckets = alloc_buckets(arena, new_capacity);
        for (size_t i = 0; i < capacity; ++i) {
            for (Entry* curr = buckets[i]; curr;) {
                Entry* next = curr->next;
                Entry** chain = new_buckets + (hash(curr->key) % new_capacity);
                curr->next = *chain;
                *chain = curr;
                curr = next;
            }
        }
        capacity = new_capacity;
        buckets = new_buckets;
    }

    static size_t hash(std::string_view key) { return hash_strn(key.data(), key.size()); }

  public:
    SymbolHashMap(DataArena& arena, size_t capacity = DEFAULT_CAP)
        : arena(arena),
          buckets(alloc_buckets(arena, capacity > DEFAULT_CAP ? capacity : DEFAULT_CAP)),
          capacity(capacity > DEFAULT_CAP ? capacity : DEFAULT_CAP) {}

    [[nodiscard]] OptId<SymbolId> at(std::string_view key) const {
        for (const Entry* curr = buckets[hash(key) % capacity]; curr; curr = curr->next) {
            if (curr->key == key) {
                return OptId<SymbolId>{curr->val};
            }
        }
        return OptId<SymbolId>{};
    }

    /// only use after `at` returns none to avoid duplicate inserts
    void insert(std::string_view key, SymbolId val) {
        if (count * 4 >= capacity * 3) {
            rehash(capacity * GROWTH_FACTOR);
        }
        Entry** chain = buckets + (hash(key) % capacity);
        Entry* entry = arena.alloc_type<Entry>();
        ::new (entry) Entry{.key = key, .val = val, .next = *chain};
        *chain = entry;
        ++count;
    }
};

} // namespace hir

#endif
