//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the GNU GPL v3. See LICENSE for details.

#ifndef COMPILER_HIR_SCOPE_HPP
#define COMPILER_HIR_SCOPE_HPP

#include "compiler/hir/inline_id_map.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include "utils/data_arena.hpp"
#include <concepts>
#include <cstdint>
#include <variant>

namespace hir {

class None {};

class Reinit {};

using MoveResultValue = std::variant<ExecId, ExecIdSliceId, None, Reinit>;

struct MoveResult : NodeWithVariantValue<MoveResult> {
    MoveResultValue value;
    [[nodiscard]] constexpr MoveResult(ExecId eid) : value{eid} {}
    [[nodiscard]] constexpr MoveResult(ExecIdSliceId esid) : value{esid} {}
    [[nodiscard]] constexpr MoveResult(None none) : value{none} {}
    [[nodiscard]] constexpr MoveResult(Reinit reinit) : value{reinit} {}
    [[nodiscard]] constexpr MoveResult() : value{None{}} {}
    constexpr explicit operator bool() const { return has_value(); }
    [[nodiscard]] constexpr bool has_value() const {
        return this->holds<ExecId>() || this->holds<ExecIdSliceId>();
    }
    [[nodiscard]] constexpr bool empty() const { return !has_value(); }
    [[nodiscard]] constexpr bool is_reinit() const { return this->holds<Reinit>(); }
};

class MoveMap {
    /// tomb = reinitialized
    InlineIdMap<DefId, OptTombId<ExecId>> defs_to_execs;
    InlineIdMap<DefId, ExecIdSliceId> defs_to_exec_slices;
    OptId<MoveMapId> parent;
    static MoveResult as_result(OptTombId<ExecId> eid) {
        return eid.is_tomb() ? MoveResult{Reinit{}} : MoveResult{eid.as_id()};
    }

  public:
    using id_type = MoveMapId;
    [[nodiscard]] MoveMap(DataArena& arena, OptId<MoveMapId> parent)
        : defs_to_execs{arena}, defs_to_exec_slices{arena}, parent{parent} {}
    /// inserts a move for a given def to be moved at a given exec
    void insert(DefId did, ExecId eid) {
        defs_to_exec_slices.remove(did);
        defs_to_execs.insert(did, eid);
    }
    void insert(DefId did, ExecIdSliceId esid) {
        defs_to_execs.remove(did);
        defs_to_exec_slices.insert(did, esid);
    }
    void reinit(DefId did) {
        defs_to_exec_slices.remove(did);
        defs_to_execs.insert(did, OptTombId<ExecId>::tomb);
    }
    void insert(DefId did, MoveResult res) {
        if (res.is_reinit()) {
            reinit(did);
        } else if (res.holds<ExecId>()) {
            insert(did, res.as<ExecId>());
        } else if (res.holds<ExecIdSliceId>()) {
            insert(did, res.as<ExecIdSliceId>());
        }
    }
    /// check for a move in the current lexical scope for the given def
    [[nodiscard]] MoveResult local_move_for(DefId did) const {
        const OptTombId<ExecId> maybe_eid = defs_to_execs.at(did);
        if (maybe_eid || maybe_eid.is_tomb()) {
            return as_result(maybe_eid);
        }
        const auto maybe_s = defs_to_exec_slices.at(did);
        if (maybe_s) {
            return maybe_s.as_id();
        }
        return {};
    }
    template <class F> void for_each_local_move(F&& f) const {
        defs_to_execs.for_each([&f](const auto entry) {
            f(entry.key(), as_result(entry.val()));
        });
        defs_to_exec_slices.for_each(
            [&f](const auto entry) { f(entry.key(), MoveResult{entry.val()}); });
    }
    [[nodiscard]] OptId<MoveMapId> parent_map() const { return parent; }
    /// check for a move in the current parents' lexical scope for the given def
    [[nodiscard]] MoveResult previous_move_for(const Context& ctx, DefId did) const;
    /// check for a move in the current lexical scope or its parents' for the given def
    [[nodiscard]] MoveResult move_for(const Context& ctx, DefId did) const;
};

struct LexicalCtx {
    ScopeId scope;
    MoveMapId map;
};

class Context;

/// most scopes define at most a couple of each kind of symbol, so keep the inline buffer small
using ScopeIdMap = InlineIdMap<SymbolId, DefId, 2>;

enum class scope_kind : uint8_t {
    namespacee,
    variable,
    type,
};

struct DummyCall {
    void operator()();
};

template <typename T> struct Tester : T, DummyCall {};

template <typename C>
concept Callable = std::is_class_v<C> && !requires(Tester<C> t) { &Tester<C>::operator(); };

struct NeverDone {
    constexpr bool operator()() const { return false; }
};

/**
 * maps SymbolId -> DefId
 * models named blocks/namespaces, such as function bodies or ctrl flow blocks
 */
class Scope {
    DataArena& arena;
    /// module, struct, and variant names
    ScopeIdMap namespaces;
    /// var foo;
    ScopeIdMap variables;
    /// structs, variants, unions, deftypes
    ScopeIdMap types;
    OptId<ScopeId> parent_;
    const bool top_level;
    void insert(SymbolId symbol, DefId def, scope_kind kind);

  public:
    // this may need to be tuned for a balance between cache locality and limited rehashing
    static constexpr size_t DEFAULT_CAP = 0x4;
    static constexpr size_t DEFAULT_SMALL_CAP = 0x8;
    using id_type = ScopeId;
    bool is_top_level() const { return top_level; };
    // constructs a non-top-level scope with a parent
    Scope(ScopeId parent, DataArena& arena);
    // constructs a scope with an optional parent
    Scope(OptId<ScopeId> parent, DataArena& arena);
    // constructs a top level scope
    Scope(DataArena& arena);
    // constructs a non-top-level scope with a given capacity parent
    Scope(OptId<ScopeId> parent, size_t capacity, DataArena& arena);
    // constructs a top level scope with a given capacity
    Scope(size_t capacity, DataArena& arena);
    enum class storage : uint8_t {
        variables,
        types,
    };
    // construct a scope with only storage for a specific kind of def
    Scope(ScopeId parent, size_t capacity, DataArena& arena, storage storage);
    static OptId<DefId> look_up(const Context& context, ScopeId local_scope_id, SymbolId symbol,
                                scope_kind kind);
    OptId<DefId> look_up_local(SymbolId symbol, scope_kind kind) const;
    static OptId<DefId> look_up_namespace(const Context& context, ScopeId local_scope,
                                          SymbolId symbol);
    static OptId<DefId> look_up_variable(const Context& context, ScopeId local_scope,
                                         SymbolId symbol);
    static OptId<DefId> look_up_type(const Context& context, ScopeId local_scope, SymbolId symbol);

    void insert_namespace(SymbolId symbol, DefId def);
    void insert_variable(SymbolId symbol, DefId def);
    void insert_type(SymbolId symbol, DefId def);

    OptId<DefId> already_defines_variable(SymbolId symbol) const;
    OptId<DefId> already_defines_type(SymbolId symbol) const;
    // looks up a namespace without checking parent scopes for any definitons
    static OptId<DefId> look_up_local_namespace(const Context& context, ScopeId local_scope,
                                                SymbolId symbol);
    static OptId<DefId> look_up_local_type(const Context& context, ScopeId local_scope,
                                           SymbolId symbol);
    static OptId<DefId> look_up_local_variable(const Context& context, ScopeId local_scope,
                                               SymbolId symbol);

    [[nodiscard]] OptId<ScopeId> parent() const noexcept { return parent_; }

    using Entry = ScopeIdMap::Entry;

    /// call some functor F for each locally namespace defined in the scope
    /// note: F must be callable with F(Scope::Entry)
    template <Callable F, std::predicate Done = NeverDone>
    void for_each_local_namespace(F f, Done done = {}) const {
        this->namespaces.for_each([&f, &done](Entry e) {
            f(e);
            return !done();
        });
    }

    /// call some functor F for each locally type defined in the scope
    /// note: F must be callable with F(Scope::Entry)
    template <Callable F, std::predicate Done = NeverDone>
    void for_each_local_type(F f, Done done = {}) const {
        this->types.for_each([&f, &done](Entry e) {
            f(e);
            return !done();
        });
    }

    /// call some functor F for each locally type defined in the scope
    /// note: F must be callable with F(Scope::Entry)
    template <Callable F, std::predicate Done = NeverDone>
    void for_each_local_variable(F f, Done done = {}) const {
        this->variables.for_each([&f, &done](Entry e) {
            f(e);
            return !done();
        });
    }
};

struct SpanScopePair {
    Span span;
    ScopeId scope;
};

} // namespace hir

#endif
