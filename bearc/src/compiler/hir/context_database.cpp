//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/context_database.hpp"
#include "compiler/hir/indexing.hpp"
#include "llvm/ADT/DenseSet.h"
#include <algorithm>
#include <filesystem>
#include <optional>

namespace {

/// guards chain walks against a malformed (cyclic) diagnostic chain
constexpr size_t MAX_DIAGNOSTIC_CHAIN_LEN = 64;

constexpr size_t UNIQUE_DIAGNOSTICS_ARENA_CAP = 0x1000;

} // namespace

using namespace hir;

ContextDatabase::DefQueryResult
ContextDatabase::query_canon_def(const std::vector<std::string>& canonical_def_name) {
    return query_def(ctx->root_scope(), canonical_def_name);
}

[[nodiscard]] ContextDatabase::DefQueryResult
ContextDatabase::query_def(Span span, const std::vector<std::string>& canonical_def_name) {
    return query_def(ctx->scope_for_span(span), canonical_def_name);
}

[[nodiscard]] ContextDatabase::DefQueryResult
ContextDatabase::query_def(ScopeId scope, const std::vector<std::string>& canonical_def_name) {
    auto def_ids = query_def_id(scope, canonical_def_name);

    auto maybe_mod = def_ids.mod_id;

    auto maybe_type = def_ids.type_id;

    auto maybe_variable = def_ids.variable_id;

    return DefQueryResult{
        .mod
        = (maybe_mod.has_value() ? std::optional<Def>(ctx->def(maybe_mod.as_id())) : std::nullopt),
        .type = (maybe_type.has_value() ? std::optional<Def>(ctx->def(maybe_type.as_id()))
                                        : std::nullopt),
        .variable
        = (maybe_variable.has_value() ? std::optional<Def>(ctx->def(maybe_variable.as_id()))
                                      : std::nullopt),
    };
}

ContextDatabase::DefIdQueryResult
ContextDatabase::query_canon_def_id(const std::vector<std::string>& canonical_def_name) {
    return query_def_id(ctx->root_scope(), canonical_def_name);
}

[[nodiscard]] ContextDatabase::DefIdQueryResult
ContextDatabase::query_def_id(Span span, const std::vector<std::string>& canonical_def_name) {
    return query_def_id(ctx->scope_for_span(span), canonical_def_name);
}

[[nodiscard]] ContextDatabase::DefIdQueryResult
ContextDatabase::query_def_id(hir::ScopeId scope,
                              const std::vector<std::string>& canonical_def_name) {
    llvm::SmallVector<SymbolId> sid_vec;
    for (const auto& s : canonical_def_name) {
        sid_vec.push_back(ctx->symbol_id(s));
    }
    IdSlice<SymbolId> sid_slice = ctx->freeze_id_vec(sid_vec);
    auto maybe_mod = ctx->look_up_scoped_namespace_bypassing_visibility(scope, sid_slice);

    auto maybe_type = ctx->look_up_scoped_type_bypassing_visibility(scope, sid_slice);

    auto maybe_variable = ctx->look_up_scoped_variable_bypassing_visibility(scope, sid_slice);
    return DefIdQueryResult{
        .mod_id = maybe_mod, .type_id = maybe_type, .variable_id = maybe_variable};
}

int ContextDatabase::diagnostic_count() const noexcept { return ctx->diagnostic_count(); }

const hir::Diagnostic& ContextDatabase::diagnostic(hir::DiagnosticId did) const {
    return ctx->diagnostic(did);
}

const hir::Exec& ContextDatabase::exec(hir::ExecId eid) const { return ctx->exec(eid); }

const hir::Def& ContextDatabase::def(hir::DefId did) const { return ctx->def(did); }

const SpanIndexEntry<ExecId>* ContextDatabase::exec_for_span(Span span) {
    return ctx->exec_for_span(span);
}

const SpanIndexEntry<TypeId>* ContextDatabase::type_for_span(Span span) {
    return ctx->type_for_span(span);
}

const SpanIndexEntry<DefId>* ContextDatabase::def_for_span(Span span) {
    return ctx->def_for_span(span);
}

OptId<TypeId> ContextDatabase::type_of_exec(ExecId eid) { return ctx->infer_type_from_exec(eid); }

const ast_stmt_t* ContextDatabase::def_ast_node(DefId did) const { return ctx->def_ast_node(did); }

/// a field, which is only reachable through `.`
static bool is_field(const Def& def) { return def.holds<DefVariable>() && def.is_ordered(); }

std::vector<DefId> ContextDatabase::names_at(Span span, const std::vector<std::string>& path) {
    const ScopeId from = ctx->scope_for_span(span);
    OptId<ScopeId> start = from;
    if (!path.empty()) {
        const DefIdQueryResult ids = query_def_id(from, path);
        const OptId<DefId> did = ids.mod_id.has_value() ? ids.mod_id : ids.type_id;
        start = did.has_value() ? ctx->try_scope_for_def(did.as_id()) : OptId<ScopeId>{};
    }
    std::vector<DefId> names;
    llvm::DenseSet<HirId> seen;
    for (OptId<ScopeId> curr = start; curr.has_value();
         curr = path.empty() ? ctx->scope(curr.as_id()).parent() : OptId<ScopeId>{}) {
        const Scope& scope = ctx->scope(curr.as_id());
        const auto add = [&](scope_kind kind) {
            return [&, kind](Scope::Entry e) {
                const Def& def = ctx->def(e.val());
                // a local declared at or after span isn't in scope yet
                const bool later_local = !scope.is_top_level() && def.holds<DefVariable>()
                                         && def.span.file_id == span.file_id
                                         && def.span.start >= span.start;
                const bool visible = path.empty() || def.pub
                                     || Scope::look_up(*ctx, from, e.key(), kind) == e.val();
                if (!is_field(def) && !later_local && visible
                    && seen.insert(e.key().raw()).second) {
                    names.push_back(e.val());
                }
            };
        };
        scope.for_each_local_variable(add(scope_kind::variable));
        scope.for_each_local_type(add(scope_kind::type));
        scope.for_each_local_namespace(add(scope_kind::namespacee));
    }
    return names;
}

std::vector<DefId> ContextDatabase::members_at(TypeId tid, Span span) {
    const OptId<ScopeId> maybe_members = ctx->try_scope_for_type(tid);
    if (maybe_members.empty()) {
        return {};
    }
    const ScopeId from = ctx->scope_for_span(span);
    std::vector<DefId> members;
    ctx->scope(maybe_members.as_id()).for_each_local_variable([&](Scope::Entry e) {
        const Def& def = ctx->def(e.val());
        const ast_stmt_t* node = ctx->def_ast_node(e.val());
        const ast_stmt_fn_decl_t* fn = !node                            ? nullptr
                                       : node->type == AST_STMT_FN_DECL ? node->stmt.fn_decl
                                       : node->type == AST_STMT_FN_PROTOTYPE
                                           ? node->stmt.fn_prototype
                                           : nullptr;
        const bool method = fn && fn->kw->type == TOK_MT;
        if ((is_field(def) || method)
            && (def.pub || ctx->scope_has_parent(from, maybe_members.as_id()))) {
            members.push_back(e.val());
        }
    });
    return members;
}

TypeId ContextDatabase::with_mut(TypeId tid, bool mut) { return ctx->with_mut(tid, mut); }

[[nodiscard]] const llvm::SmallVectorImpl<hir::DiagnosticId>&
ContextDatabase::diagnostics_for_file(hir::FileId fid) const {
    return ctx->diagnostics_for_file(fid);
}

ContextDatabase::UniqueDiagnostics::UniqueDiagnostics(ContextDatabase& db, FileId fid)
    : db{&db}, fid{fid}, arena{std::make_unique<DataArena>(UNIQUE_DIAGNOSTICS_ARENA_CAP)},
      seen_chains{std::make_unique<DiagnosticHashSet>(*db.ctx, *arena)} {}

bool ContextDatabase::UniqueDiagnostics::should_yield(DiagnosticId did) {
    DiagnosticId head = did;
    for (size_t i = 0; i < MAX_DIAGNOSTIC_CHAIN_LEN && db->diagnostic(head).prev.has_value(); ++i) {
        head = db->diagnostic(head).prev.as_id();
    }
    if (yielded_heads.contains(head.raw())) {
        return true; // another member of a chain that's already being yielded
    }
    if (seen_chains->insert(head)) {
        return false; // an equivalent chain (with a different head) was already yielded
    }
    yielded_heads.insert(head.raw());
    return true;
}

ContextDatabase::UniqueDiagnostics::iterator::iterator(UniqueDiagnostics& owner, size_t index)
    : owner{&owner}, index{index} {
    settle();
}

void ContextDatabase::UniqueDiagnostics::iterator::settle() {
    const auto& dids = owner->db->diagnostics_for_file(owner->fid);
    while (index < dids.size() && !owner->should_yield(dids[index])) {
        ++index;
    }
}

DiagnosticId ContextDatabase::UniqueDiagnostics::iterator::operator*() const {
    return owner->db->diagnostics_for_file(owner->fid)[index];
}

ContextDatabase::UniqueDiagnostics::iterator&
ContextDatabase::UniqueDiagnostics::iterator::operator++() {
    ++index;
    settle();
    return *this;
}

bool ContextDatabase::UniqueDiagnostics::iterator::operator==(std::default_sentinel_t) const {
    return !owner || index >= owner->db->diagnostics_for_file(owner->fid).size();
}

ContextDatabase::UniqueDiagnostics ContextDatabase::unique_diagnostics_for_file(FileId fid) {
    return UniqueDiagnostics{*this, fid};
}

[[nodiscard]] const compiler_error_list_t&
ContextDatabase::parser_diagnostics_for_file(hir::FileId fid) const {
    return ctx->parser_diagnostics_for_file(fid);
}

[[nodiscard]] std::string
ContextDatabase::message_for_parser_diagnostic(const compiler_error_t& err) {
    return Context::message_for_parser_diagnostic(err);
}

std::string ContextDatabase::message_for_diagnostic(hir::DiagnosticId did) {
    return diagnostic(did).message_string(*ctx);
}

namespace {

std::vector<std::pair<std::string, std::string>>
copy_overlays(std::span<const SourceOverlay> overlays) {
    std::vector<std::pair<std::string, std::string>> storage;
    storage.reserve(overlays.size());
    for (const SourceOverlay& overlay : overlays) {
        storage.emplace_back(std::filesystem::path(overlay.path).generic_string(), overlay.src);
    }
    return storage;
}

std::vector<SourceOverlay>
overlay_views(const std::vector<std::pair<std::string, std::string>>& storage) {
    std::vector<SourceOverlay> views;
    views.reserve(storage.size());
    for (const auto& [path, src] : storage) {
        views.push_back(SourceOverlay{.path = path, .src = src.c_str()});
    }
    return views;
}

} // namespace

ContextDatabase::ContextDatabase(std::vector<const char*> args_vec,
                                 std::span<const SourceOverlay> overlays)
    : args{std::make_unique<bearc_args>(
          parse_cli_args(static_cast<int>(args_vec.size()), const_cast<char**>(args_vec.data())))},
      overlay_storage{copy_overlays(overlays)},
      ctx{std::make_unique<Context>(*this->args, Context::instances::multiple,
                                    overlay_views(overlay_storage))} {}

OptId<FileId> ContextDatabase::file_id_for_path(std::string_view path) const {
    return ctx->file_id_for_path(path);
}

const char* ContextDatabase::file_name(FileId fid) const { return ctx->file_name(fid); }

std::string_view ContextDatabase::file_source(FileId fid) const {
    const FileAst& ast = ctx->ast(fid);
    return std::string_view{ast.buffer(), ast.src()->src_len};
}

bool ContextDatabase::file_is_intrinsic(FileId fid) const { return ctx->file_is_intrinsic(fid); }

std::string_view ContextDatabase::symbol(SymbolId sid) const { return ctx->symbol(sid); }

std::string_view ContextDatabase::symbol(IdIdx<SymbolId> sididx) const {
    return ctx->symbol(ctx->symbol_id(sididx));
}

std::string ContextDatabase::pretty_preview_for_def(DefId did, string_preview_mode preview_mode) {
    return def_to_pretty_string_preview(*ctx, did, preview_mode);
}

// make a pretty type string (doesn't exapnd deftypes)
std::string ContextDatabase::type_to_string_as_mentioned(hir::TypeId tid) {
    return ::type_to_string_as_mentioned(*ctx, tid);
}

// make a pretty type string (expands deftypes)
std::string ContextDatabase::type_to_string_canonical(hir::TypeId tid) {
    return type_to_string(*ctx, tid);
}

std::optional<std::string> ContextDatabase::type_to_string_at(hir::TypeId tid, Span span) {
    return type_to_string_as_mentioned_from(*ctx, tid, ctx->scope_for_span(span));
}

namespace {

struct BuiltinDoc {
    std::string_view name;
    std::string_view usage;
    std::string_view description;
};

constexpr BuiltinDoc BUILTIN_DOCS[] = {
    {"@sizeof", "@sizeof(Type)", "The size of `Type` in bytes, as a compt `usize`."},
    {"@alignof", "@alignof(Type)", "The alignment of `Type` in bytes, as a compt `usize`."},
    {"@same_type", "@same_type(Type, Type)",
     "Whether both types are exactly the same, including `mut` and references, as a compt "
     "`bool`."},
    {"@type_to_str", "@type_to_str(Type)", "The name of `Type`, as a compt `str`."},
    {"@type_id", "@type_id(Type)",
     "A compt id unique to `Type`, e.g. to `match` on types in generic code."},
    {"@static_assert", "@static_assert(condition)\n@static_assert(condition, message)",
     "Errors at compile-time if the compt `condition` is false, optionally with `message`."},
    {"@assert", "@assert(condition)\n@assert(condition, message)",
     "Panics if `condition` is false, optionally with `message`. Only checked in debug builds."},
    {"@defined", "@defined(name)",
     "Whether `name` (which may be scoped, e.g. `T..push`) names anything, as a compt `bool`."},
    {"@has_contract", "@has_contract(Type, Contract)",
     "Whether `Type` has (or gains) `Contract`, as a compt `bool`."},
    {"@all_members_have_contract", "@all_members_have_contract(Type, Contract)",
     "Whether every member of `Type` has `Contract`, as a compt `bool`, e.g. in a contract's "
     "`requires`."},
    {"@inferable_as", "@inferable_as(Type, Pattern)",
     "Whether `Type` can be inferred as `Pattern` (which may contain `var`, e.g. `*var`), as a "
     "compt `bool`."},
    {"@is_struct", "@is_struct(Type)", "Whether `Type` is a struct, as a compt `bool`."},
    {"@is_union", "@is_union(Type)", "Whether `Type` is a union, as a compt `bool`."},
    {"@is_variant", "@is_variant(Type)", "Whether `Type` is a variant, as a compt `bool`."},
    {"@is_fn_ptr", "@is_fn_ptr(Type)", "Whether `Type` is a function pointer, as a compt `bool`."},
    {"@is_arr", "@is_arr(Type)", "Whether `Type` is an array, as a compt `bool`."},
    {"@err", "@err(condition, message)",
     "Errors at compile-time with `message` if the compt `condition` is true, and yields "
     "`condition`. Has no span, use `@static_assert` when one is wanted."},
    {"@warn", "@warn(condition, message)",
     "Warns at compile-time with `message` if the compt `condition` is true, and yields "
     "`condition`."},
    {"@note", "@note(condition, message)",
     "Notes `message` at compile-time if the compt `condition` is true, and yields `condition`."},
    {"@help", "@help(condition, message)",
     "Emits `message` as help at compile-time if the compt `condition` is true, and yields "
     "`condition`."},
    {"@members_of", "@members_of(Type)",
     "The names of `Type`'s members, in order, as a compt slice of `str`."},
    {"@statics_of", "@statics_of(Type)",
     "The names of `Type`'s static members (functions, constants, ...), as a compt slice of "
     "`str`."},
    {"@id", "@id(name)",
     "The identifier named by the compt `str` `name`, e.g. `@id(\"x\")` is `x`."},
    {"@scoped_id", "@scoped_id(Scope, name)",
     "The member of `Scope` named by the compt `str` `name`, e.g. `@scoped_id(Foo, \"bar\")` is "
     "`Foo..bar`."},
    {"@todo", "@todo\n@todo(message)",
     "Marks unfinished code: errors when evaluated at compile-time, otherwise warns and panics "
     "when reached."},
    {"@panic", "@panic\n@panic(message)", "Aborts the program, optionally printing `message`."},
    {"@ptr_read", "@ptr_read(ptr)",
     "A bitwise copy of what `ptr` points to. The pointee is still owned, so the copy and the "
     "original must not both be destructed."},
    {"@ptr_write", "@ptr_write(ptr, value)",
     "Moves `value` into where `ptr` points without destructing what was there."},
    {"@forget", "@forget(value)",
     "Consumes `value` without destructing it. Its bytes aren't touched, so what it owned is "
     "leaked unless something else (e.g. a `@ptr_read` copy) took it."},
    {"@forward", "@forward(value)",
     "Passes `value` on as whatever it is: a reference stays a reference rather than being "
     "auto-dereferenced, and anything else is moved or copied as usual. For generic code where a "
     "type may be a reference, also as a place: `^@forward(self.field)`."},
    {"@in_compt", "@in_compt", "Whether the code is being evaluated at compile-time, as a `bool`."},
    {"@debug", "@debug", "Whether this is a debug build, as a compt `bool`."},
    {"@void", "@void", "The value of type `void`, e.g. for `Ok(@void)` as a `Res<void, E>`."},
};

} // namespace

std::optional<std::string> ContextDatabase::builtin_doc(std::string_view name) {
    const auto* it = std::ranges::find(BUILTIN_DOCS, name, &BuiltinDoc::name);
    if (it == std::end(BUILTIN_DOCS)) {
        return std::nullopt;
    }
    return "```bear\n" + std::string{it->usage} + "\n```\n\n" + std::string{it->description};
}

std::vector<std::string_view> ContextDatabase::builtin_names() {
    std::vector<std::string_view> names;
    names.reserve(std::size(BUILTIN_DOCS));
    for (const BuiltinDoc& builtin : BUILTIN_DOCS) {
        names.push_back(builtin.name);
    }
    return names;
}
