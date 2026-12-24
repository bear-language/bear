//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_TYPE_HPP
#define COMPILER_HIR_TYPE_HPP

#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include "utils/data_arena.hpp"
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <variant>
namespace hir {

class Context;

// ------ struct impls -------

/// do NOT reorder these
enum class builtin_type : uint8_t {
    u8 = 0,
    i8 = 1,
    u16 = 2,
    i16 = 3,
    u32 = 4,
    i32 = 5,
    u64 = 6,
    i64 = 7,
    f32 = 8,
    f64 = 9,
    voidd = 10,
    str = 11,
    nullpointer = 12,
    boolean = 13,
};

[[nodiscard]] const char* builtin_type_to_cstr(builtin_type t);

[[nodiscard]] std::optional<builtin_type>
id_tkn_slice_to_maybe_builtin(token_ptr_slice_t tkn_slice);

[[nodiscard]] bool builtin_castable_to(builtin_type from, builtin_type to);

struct TypeVar {};

struct TypeBuiltin {
    builtin_type type;
};

struct TypeStruct {
    DefId def_id;
    // gen_args_slice.has_value() means this is a concrete instatiation of a generic struct
    OptId<GenericArgIdSliceId> gen_args_slice;
    bool anonymous{false};
};

struct TypeUnion {
    DefId def_id;
};

struct TypeVariant {
    DefId def_id;
    // can be empty even if generic if this type was generated
    OptId<GenericArgIdSliceId> gen_args_slice;
    // use this to determine if generic
    bool generic = false;
};

struct TypeDeftype {
    TypeId true_type;
    DefId definition;
};

struct TypeArr {
    TypeId inner;
    OptId<ExecId> compt_size_expr;
    size_t canonical_size;
};

struct TypeSlice {
    TypeId inner;
};

struct TypeRef {
    TypeId inner;
    TypeId decayed;
};

struct TypePtr {
    TypeId inner;
};

struct TypeFnPtr {
    IdSlice<TypeId> param_types;
    OptId<TypeId> return_type;
};

// ^^^^^^ struct impls ^^^^^^^^

/// main exec union
using TypeValue = std::variant<TypeBuiltin, TypeStruct, TypeDeftype, TypeArr, TypeSlice, TypeRef,
                               TypePtr, TypeFnPtr, TypeVar, TypeVariant, TypeUnion>;

struct Type : NodeWithVariantValue<Type> {
    using id_type = TypeId;
    using value_type = TypeValue;
    TypeValue value;
    Span span;
    CanonicalTypeId canonical;
    bool mut;
    void set_value(TypeValue value) { this->value = value; }
    // compares identical types (including mut)
    static bool is_same(Context& ctx, TypeId tid1, TypeId tid2);
    // canonical should get immediately set by context
    Type(const TypeValue& value, Span span, bool mut)
        : value{value}, span{span}, canonical{HIR_ID_NONE}, mut{mut} {}

    constexpr OptId<TypeId> try_inner() const {
        using OTid = OptId<TypeId>;
        auto vs = Ovld{
            [](const TypeBuiltin&) -> OTid { return OTid{}; },
            [](const TypeStruct&) -> OTid { return OTid{}; },
            [](const TypeVariant&) -> OTid { return OTid{}; },
            [](const TypeUnion&) -> OTid { return OTid{}; },
            [](const TypeDeftype&) -> OTid { return OTid{}; },
            [](const TypeArr& t) -> OTid { return t.inner; },
            [](const TypeSlice& t) -> OTid { return t.inner; },
            [](const TypeRef& t) -> OTid { return t.inner; },
            [](const TypePtr& t) -> OTid { return t.inner; },
            [](const TypeFnPtr&) -> OTid { return OTid{}; },
            [](const TypeVar&) -> OTid { return OTid{}; },
        };
        return visit_exhaustive(vs, value);
    }

    // either a typed pointer, *void, or nullptr
    constexpr bool is_pointer_type() const {
        auto vs = Ovld{
            [](const TypeBuiltin& t) -> bool { return t.type == builtin_type::nullpointer; },
            [](const TypeStruct&) -> bool { return {}; },
            [](const TypeVariant&) -> bool { return {}; },
            [](const TypeUnion&) -> bool { return {}; },
            [](const TypeDeftype&) -> bool { return {}; },
            [](const TypeArr&) -> bool { return {}; },
            [](const TypeSlice&) -> bool { return {}; },
            [](const TypeRef&) -> bool { return {}; },
            [](const TypePtr&) -> bool { return true; },
            [](const TypeFnPtr&) -> bool { return true; },
            [](const TypeVar&) -> bool { return {}; },
        };
        return visit(vs);
    }

    /// assume cannonical type of this != cannonical type of other
    constexpr bool castable_to(const Type& other) const {
        auto vs = Ovld{
            [&other](const TypeBuiltin& t) -> bool {
                if (t.type == builtin_type::nullpointer) {
                    return other.holds<TypePtr>();
                }
                return other.holds<TypeBuiltin>()
                       && builtin_castable_to(t.type, other.as<TypeBuiltin>().type);
            },
            [&other](const TypePtr&) -> bool { return other.holds<TypePtr>(); },
            [](const TypeStruct&) -> bool { return {}; },
            [](const TypeVariant&) -> bool { return {}; },
            [](const TypeUnion&) -> bool { return {}; },
            [](const TypeDeftype&) -> bool { return {}; },
            [](const TypeArr&) -> bool { return {}; },
            [](const TypeSlice&) -> bool { return {}; },
            [](const TypeRef&) -> bool { return {}; },
            [](const TypeFnPtr&) -> bool { return {}; },
            [](const TypeVar&) -> bool { return {}; },
        };

        return visit(vs);
    }
};

template <class F>
concept TypeTransformerFunctor = requires(F f, Context& context, const Type& t1, const Type& t2) {
    typename F::value_type;
    // constructor must take a const ref to a context
    { F{context} };
    // single invocation
    { f(t1) } -> std::convertible_to<typename F::value_type>;
    // double invocation
    { f(t1, t2) } -> std::convertible_to<typename F::value_type>;
    {
        f.transform(std::declval<typename F::value_type>(), std::declval<typename F::value_type>())
    } -> std::convertible_to<typename F::value_type>;
};

template <TypeTransformerFunctor F> class TypeTransformer {
    Context& context;
    F functor;
    Type get_type(TypeId tid) const noexcept;
    Type get_type_as_mentioned(TypeId tid) const noexcept;

    F::value_type invoke(TypeId tid, auto get_type_functor);
    F::value_type invoke(TypeId tid1, TypeId tid2, auto get_type_functor);

  public:
    template <typename... Args>
    TypeTransformer(Context& context, Args&... args)
        : context(context), functor{context, args...} {}
    F::value_type operator()(TypeId tid1, TypeId tid2);
    F::value_type operator()(TypeId tid);
    F::value_type invoke_as_mentioned(TypeId tid);
    F::value_type invoke_as_mentioned(TypeId tid1, TypeId tid2);
};

template <class C>
concept ConsiderMut = requires(C c) {
    { c.considers_mut() } -> std::convertible_to<bool>;
};

struct DoConsiderMut {
    static consteval bool considers_mut() { return true; }
};
// using this means mut-ness will need to be considered effectively lazily, consider the outermost
// mut at any given time
struct DoNotConsiderMut {
    static consteval bool considers_mut() { return false; }
};

template <ConsiderMut C> class TypeComparator {
    Context& context;

  public:
    using value_type = bool;
    TypeComparator(Context& context) : context(context) {}
    bool operator()(const Type& t1, const Type& t2) const;
    // single invocation -> mismatch => false
    bool operator()(const Type&) const { return false; }
    static bool transform(bool res1, bool res2) { return res1 && res2; }
    static consteval bool considers_mut() { return C::considers_mut(); }
};

template <ConsiderMut C> class TypeInferer {
    Context& context;

  public:
    using value_type = bool;
    TypeInferer(Context& context) : context(context) {}
    bool operator()(const Type& t1, const Type& t2) const;
    // single invocation -> doesn't matter => true
    bool operator()(const Type&) const { return true; }
    static bool transform(bool res1, bool res2) { return res1 && res2; }
    static consteval bool considers_mut() { return C::considers_mut(); }
};

class TypeContainsMut {
    Context& context;

  public:
    using value_type = bool;
    TypeContainsMut(Context& context) : context(context) {}
    bool operator()(const Type&, const Type&) const {
        assert(false
               && "double invocation should not be called when checking if a type contains mut");
        return 0;
    }
    bool operator()(const Type& t1) const;
    static bool transform(bool res1, bool res2) { return res1 || res2; }
};

template <typename T> class TypeContainsSome {
    Context& context;

  public:
    using value_type = bool;
    TypeContainsSome(Context& context) : context(context) {}
    bool operator()(const Type&, const Type&) const {
        assert(
            false
            && "double invocation should not be called when checking if a type contains a deftype");
        return 0;
    }
    bool operator()(const Type& t1) const;
    static bool transform(bool res1, bool res2) { return res1 || res2; }
};

using TypeContainsVar = TypeContainsSome<TypeVar>;

using TypeContainsDeftype = TypeContainsSome<TypeDeftype>;

template <ConsiderMut C> class TypeHasher {
    Context& context;

  public:
    using value_type = HirSize;
    TypeHasher(Context& context) : context(context) {}
    // probably not needed for the hasher
    size_t operator()(const Type&, const Type&) const {
        assert(false && "double invocation should not be called when hashing");
        return 0;
    }
    size_t operator()(const Type& t1) const;
    static size_t transform(size_t res1, size_t res2);
    static consteval bool considers_mut() { return C::considers_mut(); }
};

struct TypeToStringValue {
    std::string str;
};

/// shared by every nested printer of one type
struct TypeToStringState {
    HirSize nodes_left;
    /// if set, names are qualified enough to resolve from this scope
    OptId<ScopeId> from{};
    /// something can't be written to resolve from `from`, however it's qualified
    bool unnameable{false};
    /// names are written with their full path, for symbols
    bool fully_qualified{false};
};

template <ConsiderMut C> class TypeToString {
    Context& context;
    TypeToStringState own_state{.nodes_left = MAX_NODES};
    TypeToStringState& state;
    [[nodiscard]] std::string name_of(DefId did) const;

  public:
    static constexpr HirSize MAX_NODES = 512;
    using value_type = TypeToStringValue;
    TypeToString(Context& context) : context(context), state(own_state) {}
    TypeToString(Context& context, TypeToStringState& state) : context(context), state(state) {}
    TypeToString(const TypeToString&) = delete;
    TypeToString& operator=(const TypeToString&) = delete;
    [[nodiscard]] std::string nested(TypeId tid) const;
    // probably not needed for the hasher
    TypeToStringValue operator()(const Type&, const Type&) const {
        assert(false && "double invocation should not be called when using ToString");
        return {};
    }
    TypeToStringValue operator()(const Type& t1) const;
    static TypeToStringValue transform(TypeToStringValue res1, TypeToStringValue res2);
    static consteval bool considers_mut() { return C::considers_mut(); }
};

class CanonicalTypeTable {
    struct Entry {
        TypeId key_id;
        CanonicalTypeId val;
        size_t hash;
        Entry* next;
        Entry(TypeId key_id, CanonicalTypeId val, size_t hash, Entry* next)
            : key_id(key_id), val(val), hash(hash), next(next) {}
    };
    static constexpr size_t DEFAULT_CAP = 128;
    static constexpr double LOAD_FACTOR = 1.25;
    static constexpr size_t GROWTH_FACTOR = 2;
    // internally, this consider mut recursively:
    using considerer_type = DoConsiderMut;
    Context& context;
    DataArena& arena;

    Entry** buckets;
    size_t count;
    size_t capacity;

    void rehash(size_t new_capacity);
    bool same_structure(TypeId tid1, TypeId tid2) const;
    size_t hash(TypeId type) const;
    static size_t index(size_t hash, size_t cap);
    static void put_new_head_on_chain(Entry** chain, Entry* new_entry);
    // only use after at returns none to avoid duplicate inserts
    void insert(TypeId tid, CanonicalTypeId cid);

  public:
    CanonicalTypeTable(Context& context, DataArena& arena, HirSize capacity);
    OptId<CanonicalTypeId> at(TypeId tid) const;
    [[nodiscard]] CanonicalTypeId canonical(TypeId tid);
};

// function to determine whether a type contains mut
[[nodiscard]] bool contains_mut(Context& ctx, TypeId tid);

[[nodiscard]] bool contains_deftype(Context& ctx, TypeId tid);

// converts a TypeId to a string
[[nodiscard]] std::string type_to_string_with_akas(Context& ctx, TypeId tid);
// converts a TypeId to a string without any muts
[[nodiscard]] std::string type_to_string_with_akas_without_muts(Context& ctx, TypeId tid);

// converts a TypeId to a string
[[nodiscard]] std::string type_to_string(Context& ctx, TypeId tid);
// converts a TypeId to a string without any muts
[[nodiscard]] std::string type_to_string_without_muts(Context& ctx, TypeId tid);

// converts a TypeId to a string
[[nodiscard]] std::string type_to_string_as_mentioned(Context& ctx, TypeId tid);
// converts a TypeId to a string without any muts
[[nodiscard]] std::string type_to_string_as_mentioned_without_muts(Context& ctx, TypeId tid);
/// as mentioned, but written to resolve from a scope, nullopt if that's impossible
[[nodiscard]] std::optional<std::string> type_to_string_as_mentioned_from(Context& ctx, TypeId tid,
                                                                          ScopeId from);

[[nodiscard]] bool builtin_type_has_binary_op(builtin_type type, binary_op op);

[[nodiscard]] bool builtin_type_has_unary_op(builtin_type type, unary_op op);
} // namespace hir

#endif
