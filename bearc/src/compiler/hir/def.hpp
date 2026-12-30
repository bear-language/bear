//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_DEF_H
#define COMPILER_HIR_DEF_H

#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include <cstdint>
#include <utility>
#include <variant>

namespace hir {

// ------ struct impls -------

struct DefMalformed {};

struct DefModule {
    ScopeId scope;
};

struct TypeToStringState;

struct DefFunction {

    struct ParamResolResult {
        IdSlice<DefId> params;
        bool poisoned = false;
    };

    IdSlice<DefId> params;
    IdSlice<TypeId> param_types;
    IdSlice<DefId> locals{};
    OptId<TypeId> return_type;
    OptId<ExecId> body;
    /// if this function was derived from an original generic function
    OptId<DefId> original{};
    // generic args, if any
    OptId<GenericArgIdSliceId> maybe_generic_args;
    // to access a map from canonical compt (same mechanism as generic) args to memoized ExecId
    OptId<CanonicalComptArgsIdMapId> maybe_compt_args_map_id{};
    // canonical compt args whose evaluation already failed (and was diagnosed); used as a set
    OptId<CanonicalComptArgsIdMapId> maybe_compt_failed_args_map_id{};
    OptId<TypeId> maybe_cached_fn_ptr_tid{};
    bool discardable = false;
    bool takes_self = false;
    bool variadic = false;
    bool posioned = false;
    /// its `requires` is false, so its body is unchecked and any use errors
    bool requires_unmet = false;
    /// why, if its `requires` says so
    OptId<SymbolId> requires_msg{};
    bool infinite_recursion = false;
    bool drop_glue = false;
    void poison() { posioned = true; }
    bool poisoned() const noexcept { return posioned; }
    bool infinitely_recurses() const noexcept { return infinite_recursion; }
    void poison_infinite_recursion() noexcept {
        posioned = true;
        infinite_recursion = true;
    }
};

struct DefGenericFunction {
    /// maps canonical lists of generics args to concrete instatiations
    CanonicalGenericArgsIdMapId generics_args_to_concrete_defs_map;
    IdSlice<GenericParamId> generic_params;
    HirSize param_cnt{};
};

struct DefFunctionPrototype {
    IdSlice<DefId> params;
    /// a pack param contributes its tuple's members, so this can be longer than `params`
    IdSlice<TypeId> param_types;
    OptId<TypeId> return_type;
    bool takes_self{};
    bool discardable{};
    /// part of the signature failed to resolve
    bool poisoned{};
};

struct DefVariable {
    TypeId type_id;
    /// none if there's nothing to solve (e.g. no initializer), tomb if solving it failed
    OptTombId<ExecId> compt_value{};
    // to supress uneeded warnings when functions are just tryna satisfy some gosh darn contracts in
    // peace
    bool allow_needless_mut{};
};

struct DefStruct {
    ScopeId scope;
    /// data members/fields, not functions
    IdSlice<DefId> ordered_members;
    IdSlice<DefId> contracts;
    HirSize contract_spans_begin{};
    /// if this struct was derived from an original generic struct
    OptId<DefId> original;
    // generic args, if any
    OptId<GenericArgIdSliceId> maybe_generic_args;
    bool anonymous{false};
    /// if this struct is a closure, the function it was written in
    OptId<DefId> closure_in{};
    /// index among that function's closures
    HirSize closure_idx{};
};

struct DefGenericStruct {
    /// maps canonical lists of generics args to concrete instatiations
    CanonicalGenericArgsIdMapId generics_args_to_concrete_defs_map;
    IdSlice<GenericParamId> generic_params;
};

struct DefVariant {
    ScopeId scope;
    /// variant possiblities
    IdSlice<DefId> ordered_members;
    /// if this variant was derived from an original generic variant
    OptId<DefId> original;
    // generic args, if any
    OptId<GenericArgIdSliceId> maybe_generic_args;

    HirSize byte_count_for_discriminant() const {
        const auto mems = ordered_members;

        if (mems.len() <= UINT8_MAX) {
            return 1;
        }
        if (mems.len() <= UINT16_MAX) {
            return 2;
        }
        if (mems.len() <= UINT32_MAX) {
            return 4;
        }
        return 8; // i guess bro
    }
    builtin_type type_of_discriminant() const {
        const auto mems = ordered_members;

        if (mems.len() <= UINT8_MAX) {
            return builtin_type::i8;
        }
        if (mems.len() <= UINT16_MAX) {
            return builtin_type::i16;
        }
        if (mems.len() <= UINT32_MAX) {
            return builtin_type::i32;
        }
        return builtin_type::i64; // i guess bro
    }
};

struct DefGenericVariant {
    /// maps canonical lists of generics args to concrete instatiations
    CanonicalGenericArgsIdMapId generics_args_to_concrete_defs_map;
    IdSlice<GenericParamId> generic_params;
};

struct DefGenericVariantField {
    DefId generic_variant;
};

struct DefVariantField {
    /// pointing to DefVariables which containg type and name info
    ScopeId scope;
    IdSlice<DefId> members;
    /// `implicit Some(T)`: values convertible to the sole member implicitly wrap into this field
    bool implicit{false};
};

struct DefUnion {
    ScopeId scope;
    // members, in order (although order doesn't matter much)
    IdSlice<DefId> ordered_members;
};

struct DefContract {
    IdSlice<DefId> funcs;
    IdSlice<DefId> associated_types;
    ScopeId scope;
    /// if this contract was derived from an original generic contract
    OptId<DefId> original;
    OptId<GenericArgIdSliceId> maybe_generic_args;
};

struct DefGenericContract {
    /// maps canonical lists of generics args to concrete instatiations
    CanonicalGenericArgsIdMapId generics_args_to_concrete_defs_map;
    IdSlice<GenericParamId> generic_params;
};

struct DefContractImpl {
    ScopeId scope;
    DefId contract;
    TypeId for_type;
};

struct DefDeftype {
    TypeId type;
    bool associated = false;
};

struct DefScopeWrapper {
    ScopeId scope;
};

struct DefUnevaluated {};

// ^^^^^^ struct impls ^^^^^^^^

/// main exec variant
using DefValue
    = std::variant<DefModule, DefFunction, DefGenericFunction, DefFunctionPrototype, DefVariable,
                   DefStruct, DefGenericStruct, DefVariant, DefGenericVariant, DefVariantField,
                   DefGenericVariantField, DefUnion, DefGenericContract, DefContract,
                   DefContractImpl, DefDeftype, DefScopeWrapper, DefUnevaluated, DefMalformed>;

enum class abi_lang : uint8_t {
    bear = 0,
    c,
};

/// main exec structure, corresponds to an hir_exec_id_t
struct Def : NodeWithVariantValue<Def> {
    /// represents the resolution state corresponding to an hir::DefId
    enum class resol_state : uint8_t {
        unvisited = 0,
        top_level_visited,
        // can help catch circular defintions
        in_progress,
        attempting_insantiation,
        resolved,
    };
    static const char* resol_state_to_str(resol_state st) {
        switch (st) {
        case resol_state::unvisited:
            return "unvisited";
        case resol_state::top_level_visited:
            return "top_level_visited";
        case resol_state::in_progress:
            return "in_progress";
        case resol_state::resolved:
            return "resolved";
        case resol_state::attempting_insantiation:
            return "attempting insantiation";
        }
        std::unreachable();
        return nullptr;
    }

    /// represents the mention state corresponding to an hir::DefId
    enum class mention_state : uint8_t {
        unused = 0,
        used,
        mutated,          // implies used
        used_and_mutated, // implies used and mutated
    };

    using id_type = DefId;
    /// underlying structure
    DefValue value;
    /// span in src
    Span span;
    /// id corresponding to the interned identifier
    SymbolId name;
    /// parent's definition, if any
    OptId<DefId> parent;
    static constexpr HirSize UNORDERED = HIR_SIZE_MAX;
    /// indicates member's order in a struct, equals NOT_ORDERED if unordered
    HirSize member_idx = UNORDERED;
    /// indicates pub (true) or hid (false) visibility
    bool pub = false;
    /// indicates compt (compile-time)
    bool compt = false;
    /// indicates static (storage duration)
    bool statik = false;
    /// indicates generic
    bool generic = false;
    /// indicates alignment preference, 0 = default alignment
    uint8_t alignment_preference = 0;
    /// indicates a struct member that takes no space if its type holds nothing
    bool maybe_zero_sized = false;
    /// indicates ABI
    abi_lang abi = abi_lang::bear;
    /// indicates if this def is top level
    bool top_level{false};
    /// indicates a function in an `export` block
    bool exported{false};

    Def(DefValue value, SymbolId name, bool pub, bool compt, bool statik, bool generic, Span span,
        OptId<DefId> parent, enum abi_lang abi = abi_lang::bear)
        : value{value}, span{span}, name{name}, parent{parent}, pub{pub}, compt{compt},
          statik{statik}, generic{generic}, abi{abi} {}

    Def(DefValue value, SymbolId name, bool pub, bool compt, bool statik, bool generic, Span span,
        OptId<DefId> parent, bool top_level, enum abi_lang abi = abi_lang::bear)
        : value{value}, span{span}, name{name}, parent{parent}, pub{pub}, compt{compt},
          statik{statik}, generic{generic}, abi{abi}, top_level{top_level} {}

    Def(DefValue value, SymbolId name, bool pub, bool compt, bool statik, bool generic, Span span,
        OptId<DefId> parent, uint8_t alignment_preference, bool top_level,
        enum abi_lang abi = abi_lang::bear)
        : value{value}, span{span}, name{name}, parent{parent}, pub{pub}, compt{compt},
          statik{statik}, generic{generic}, alignment_preference{alignment_preference}, abi{abi},
          top_level{top_level} {}

    Def(DefValue value, SymbolId name, bool pub, bool compt, bool statik, bool generic, Span span,
        OptId<DefId> parent, uint8_t alignment_preference, HirSize member_idx,
        enum abi_lang abi = abi_lang::bear)
        : value{value}, span{span}, name{name}, parent{parent}, member_idx{member_idx}, pub{pub},
          compt{compt}, statik{statik}, generic{generic},
          alignment_preference{alignment_preference}, abi{abi} {
        // ordered statik is malformed
        assert(!(is_ordered() && statik));
    }

    Def(SymbolId name, bool pub, Span span)
        : value{DefUnevaluated{}}, span{span}, name{name}, pub{pub} {}

    void set_value(DefValue value) { this->value = value; }
    bool is_ordered() const noexcept { return member_idx != UNORDERED; };
};

[[nodiscard]] std::string def_to_string(Context& ctx, DefId did);

/// full path with generic args, unambiguous across modules, for symbols rather than diagnostics
[[nodiscard]] std::string fully_qualified_name(Context& ctx, DefId did);
[[nodiscard]] std::string fully_qualified_name(Context& ctx, DefId did, TypeToStringState& state);

enum class string_preview_mode : uint8_t {
    /// just the string, not wrapped in ticks
    no_ticks,
    /// ```
    /// <str>
    /// ```
    ticks,
    /// ```bear
    /// <str>
    /// ```
    ticks_bear,
};

[[nodiscard]] std::string def_to_pretty_string_preview(Context& ctx, DefId did,
                                                       string_preview_mode preview_mode
                                                       = string_preview_mode::no_ticks);

[[nodiscard]] std::string scope_to_string(Context& ctx, ScopeId scope);

} // namespace hir

#endif
