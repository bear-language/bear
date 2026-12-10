//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/scope.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/indexing.hpp"
#include "utils/data_arena.hpp"
#include <assert.h>
#include <optional>
#include <stddef.h>
#include <utility>

namespace hir {

[[nodiscard]] MoveResult MoveMap::previous_move_for(const Context& ctx, DefId did) const {
    // only check parent, not this map
    if (parent.has_value()) {
        return ctx.move_map(parent.as_id()).move_for(ctx, did);
    }
    return {};
}

[[nodiscard]] MoveResult MoveMap::move_for(const Context& ctx, DefId did) const {
    const auto res = local_move_for(did);
    if (res.is_reinit()) {
        return {};
    }
    if (res) {
        return res;
    }
    // try parent
    if (parent.has_value()) {
        return ctx.move_map(parent.as_id()).move_for(ctx, did);
    }
    return {};
}

Scope::Scope(ScopeId parent, DataArena& arena) : Scope(OptId<ScopeId>{parent}, arena) {}

Scope::Scope(OptId<ScopeId> parent, DataArena& arena)
    : arena(arena), namespaces(arena, DEFAULT_CAP), variables(arena, DEFAULT_CAP),
      types(arena, DEFAULT_CAP), parent_(parent), top_level(false) {}

Scope::Scope(DataArena& arena) : Scope{std::nullopt, arena} {}

Scope::Scope(OptId<ScopeId> parent, size_t capacity, DataArena& arena)
    : arena(arena), namespaces(arena, capacity), variables(arena, capacity), types(arena, capacity),
      parent_(parent), top_level(false) {}

Scope::Scope(size_t capacity, DataArena& arena)
    : arena(arena), namespaces(arena, capacity), variables(arena, capacity), types(arena, capacity),
      top_level(true) {}

Scope::Scope(ScopeId parent, size_t capacity, DataArena& arena, storage storage)
    : arena(arena), namespaces(arena, 0),
      variables(arena, storage == storage::variables ? capacity : 0),
      types(arena, storage == storage::types ? capacity : 0), parent_{parent}, top_level(true) {
    assert(storage == storage::variables);
}

OptId<DefId> Scope::look_up_local(SymbolId symbol, scope_kind kind) const {
    switch (kind) {
    case scope_kind::namespacee:
        return namespaces.at(symbol);
    case scope_kind::variable:
        return variables.at(symbol);
    case scope_kind::type:
        return types.at(symbol);
    }
    std::unreachable();
}

OptId<DefId> Scope::look_up(const Context& context, ScopeId local_scope_id, SymbolId symbol,
                            scope_kind kind) {

    if (!local_scope_id.raw()) {
        return std::nullopt;
    }
    // init curr scope local scope
    const Scope* local_scope = &context.scope(local_scope_id);
    const Scope* curr_scope = local_scope;
    ScopeId curr_scope_id = local_scope_id;
    // begin search logic
    OptId<DefId> def{};

    // start walking scopes from local thru parents
    while (!def.raw()) {
        curr_scope = &context.scope(curr_scope_id);
        def = curr_scope->look_up_local(symbol, kind);
        if (def.raw()) {
            break; // hit, stop now since we allow shadowing
        }
        const OptId<ScopeId> parent_scope_id = curr_scope->parent_;
        if (parent_scope_id.empty()) {
            break; // no more parents, stop traversing
        }
        curr_scope_id = parent_scope_id.as_id();
    }
    return def;
}

OptId<DefId> Scope::look_up_namespace(const Context& context, ScopeId local_scope,

                                      SymbolId symbol) {
    return look_up(context, local_scope, symbol, scope_kind::namespacee);
}
OptId<DefId> Scope::look_up_variable(const Context& context, ScopeId local_scope, SymbolId symbol) {
    return look_up(context, local_scope, symbol, scope_kind::variable);
}
OptId<DefId> Scope::look_up_type(const Context& context, ScopeId local_scope, SymbolId symbol) {
    return look_up(context, local_scope, symbol, scope_kind::type);
}

// ------------------ insert helpers ----------------------

/// insert symbol -> def into a named hir_scope
void Scope::insert(SymbolId symbol, DefId def, scope_kind kind) {
    switch (kind) {
    case scope_kind::namespacee:
        this->namespaces.insert(symbol, def);
        break;
    case scope_kind::variable:
        this->variables.insert(symbol, def);
        break;
    case scope_kind::type:
        this->types.insert(symbol, def);
        break;
    }
}

void Scope::insert_namespace(SymbolId symbol, DefId def) {
    insert(symbol, def, scope_kind::namespacee);
}
void Scope::insert_variable(SymbolId symbol, DefId def) {
    insert(symbol, def, scope_kind::variable);
}
void Scope::insert_type(SymbolId symbol, DefId def) { insert(symbol, def, scope_kind::type); }

OptId<DefId> Scope::already_defines_variable(SymbolId symbol) const { return variables.at(symbol); }
OptId<DefId> Scope::already_defines_type(SymbolId symbol) const { return types.at(symbol); }
OptId<DefId> Scope::look_up_local_namespace(const Context& context, ScopeId local_scope,
                                            SymbolId symbol) {
    return context.scope(local_scope).namespaces.at(symbol);
}

OptId<DefId> Scope::look_up_local_type(const Context& context, ScopeId local_scope,
                                       SymbolId symbol) {
    return context.scope(local_scope).types.at(symbol);
}

OptId<DefId> Scope::look_up_local_variable(const Context& context, ScopeId local_scope,
                                           SymbolId symbol) {
    return context.scope(local_scope).variables.at(symbol);
}

} // namespace hir
