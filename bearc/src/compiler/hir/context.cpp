//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/context.hpp"
#include "cli/args.h"
#include "cli/import_path.h"
#include "compiler/ast/expr.h"
#include "compiler/ast/printer.h"
#include "compiler/ast/stmt.h"
#include "compiler/ast/stmt_slice.h"
#include "compiler/hir/ast_visitor.hpp"
#include "compiler/hir/compt_expr_solver.hpp"
#include "compiler/hir/def.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/diagnostic_hash_map.hpp"
#include "compiler/hir/exec.hpp"
#include "compiler/hir/expr_solver_common.hpp"
#include "compiler/hir/file.hpp"
#include "compiler/hir/generic.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/scope.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/type_resolver.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include "compiler/parser/token_eaters.h"
#include "compiler/token.h"
#include "utils/ansi_codes.h"
#include "utils/data_arena.hpp"
#include "utils/log.hpp"
#include "utils/stack.hpp"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Program.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <stddef.h>
#include <string_view>
#include <thread>
#include <utility>
namespace hir {

static std::filesystem::path find_bear_dir_from(std::filesystem::path dir) {
    std::error_code err;
    while (!dir.empty()) {
        for (std::filesystem::path candidate : {dir / "bear", dir / "lib" / "bear"}) {
            if (std::filesystem::is_regular_file(candidate / "std" / "bear.br", err)) {
                return candidate;
            }
        }
        if (dir.parent_path() == dir) {
            break;
        }
        dir = dir.parent_path();
    }
    return {};
}

static std::filesystem::path find_bear_dir(const std::filesystem::path& root_file) {
    std::filesystem::path found = find_bear_dir_from(root_file.parent_path());
    if (found.empty()) {
        std::error_code err;
        const std::filesystem::path exe = std::filesystem::weakly_canonical(executable_path(), err);
        if (!err && !exe.empty()) {
            found = find_bear_dir_from(exe.parent_path());
        }
    }
    // tools linking libbearc (like bearls) may be installed away from std, so try the user's bearc
    if (found.empty()) {
        if (const auto bearc = llvm::sys::findProgramByName("bearc")) {
            std::error_code err;
            const std::filesystem::path exe = std::filesystem::canonical(*bearc, err);
            if (!err) {
                found = find_bear_dir_from(exe.parent_path());
            }
        }
    }
    return found;
}

static constexpr size_t DEFAULT_ARENA_CAP = 0x4000;
static constexpr size_t DEFAULT_SYMBOL_ARENA_CAP = DEFAULT_ARENA_CAP;
static constexpr size_t DEFAULT_SCOPE_ARENA_CAP = DEFAULT_ARENA_CAP;
static constexpr size_t DEFAULT_CANONICAL_TYPE_ARENA_CAP = DEFAULT_ARENA_CAP;
static constexpr size_t DEFAULT_CANONICAL_GEN_ARGS_ARENA_CAP = DEFAULT_ARENA_CAP;
static constexpr size_t DEFAULT_ID_MAP_ARENA_CAP
    = 0x10000; // increase if any other top level maps need to be mades
static constexpr size_t SMALL_ARENA_CAP = 0x1000;
static constexpr size_t DEFAULT_TEMP_SCOPE_ARENA_CAP = 0x10000;
static constexpr size_t DEFAULT_SYM_TO_FILE_ID_MAP_CAP = 0x80;
static constexpr size_t DEFAULT_SCOPE_VEC_CAP = 0x100;
static constexpr size_t DEFAULT_FILE_VEC_CAP = 0x80;
static constexpr size_t DEFAULT_FILE_AST_VEC_CAP = DEFAULT_FILE_VEC_CAP;
static constexpr size_t DEFAULT_FILE_ID_VEC_CAP = 0x200;
static constexpr size_t DEFAULT_SYMBOL_VEC_CAP = 0x800;
static constexpr size_t DEFAULT_EXEC_VEC_CAP = 0x800;
static constexpr size_t DEFAULT_DEF_CAP = 0x800;
static constexpr size_t DEFAULT_TYPE_CAP = 0x800;
static constexpr size_t DEFAULT_CANONICAL_TYPE_VEC_CAP = 0x100;
static constexpr size_t DEFAULT_GENERIC_ARG_VEC_CAP = 0x400;
static constexpr HirSize EXPECTED_HIGH_NUM_IMPORTS = 128;
static constexpr size_t DEFAULT_DIAG_NUM = 0x100;
static constexpr size_t DEFAULT_DEF_SLICE_COUNT = 0x100;
static constexpr size_t DEFAULT_CANONICAL_TT_CAP = 0x1000;
static constexpr size_t DEFAULT_CANONICAL_GEN_ARGS_CAP = 0x1000;
static constexpr size_t DEFAULT_CANONICAL_COMPT_ARGS_CAP = 0x4000;
static constexpr size_t DEFAULT_BLOCK_CAP = 0x400;
static constexpr size_t DEFAULT_EXPRS_CAP = 0x200;

Context::Context(const bearc_args_t& args) : Context(args, instances::multiple) {}

Context::Context(const bearc_args_t& args, instances instances)
    : Context(args, instances, {}, /*do_register_spans*/ false) {}

std::atomic<bool> Context::one_instance_status = true;

Context::Context(const bearc_args_t& args, instances instances,
                 std::span<const SourceOverlay> source_overlays, bool do_register_spans)
    : file_ids{DEFAULT_FILE_ID_VEC_CAP}, files{DEFAULT_FILE_VEC_CAP},
      id_map_arena{DEFAULT_ID_MAP_ARENA_CAP},
      symbol_id_to_file_id_map{id_map_arena, DEFAULT_SYM_TO_FILE_ID_MAP_CAP},
      file_asts{DEFAULT_FILE_AST_VEC_CAP}, intrinsic_files_set_arena(SMALL_ARENA_CAP),
      intrinsic_files{intrinsic_files_set_arena, 0x2}, importer_to_importees{DEFAULT_FILE_VEC_CAP},
      importee_to_importers{DEFAULT_FILE_VEC_CAP}, file_to_diagnostics{EXPECTED_HIGH_NUM_IMPORTS},
      file_to_generic_inst_cnts{EXPECTED_HIGH_NUM_IMPORTS}, scope_arena{DEFAULT_SCOPE_ARENA_CAP},
      scopes{DEFAULT_SCOPE_VEC_CAP},
      temp_scope_arena{std::make_unique<DataArena>(DEFAULT_TEMP_SCOPE_ARENA_CAP)},
      move_maps_arena{DEFAULT_ARENA_CAP}, move_maps(DEFAULT_SCOPE_VEC_CAP),
      symbol_storage_arena{DEFAULT_SYMBOL_ARENA_CAP}, symbol_map_arena{DEFAULT_SYMBOL_ARENA_CAP},
      str_to_symbol_id_map{symbol_map_arena}, symbol_ids{DEFAULT_SYMBOL_VEC_CAP},
      symbols{DEFAULT_SYMBOL_VEC_CAP}, exec_ids{DEFAULT_EXEC_VEC_CAP}, execs{DEFAULT_EXEC_VEC_CAP},
      exec_slices{DEFAULT_EXEC_VEC_CAP}, blocks{DEFAULT_BLOCK_CAP}, def_ids{DEFAULT_DEF_CAP},
      defs{DEFAULT_DEF_CAP}, def_resol_states{DEFAULT_DEF_CAP}, def_ast_nodes(DEFAULT_DEF_CAP),
      exprs{DEFAULT_EXPRS_CAP}, def_to_exprs_arena(DEFAULT_ARENA_CAP),
      def_to_exprs{def_to_exprs_arena, DEFAULT_EXPRS_CAP}, def_mention_states{DEFAULT_DEF_CAP},
      def_to_scope{id_map_arena, DEFAULT_DEF_CAP},
      def_to_scope_for_funcs{id_map_arena, DEFAULT_DEF_CAP}, ordered_def_slices{DEFAULT_DEF_CAP},
      def_to_ordered_def_slice_id{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      def_to_static_def_slice_id{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      contract_set_arena{DEFAULT_ARENA_CAP}, struct_did_to_contract_set_id_arena{DEFAULT_ARENA_CAP},
      struct_did_to_contract_set_id(struct_did_to_contract_set_id_arena, DEFAULT_DEF_CAP),
      contract_sets{DEFAULT_DEF_CAP},
      canon_tid_to_contract_set_id{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      canon_tid_to_method_scope{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      def_to_non_copyable_cause_arena{DEFAULT_ARENA_CAP},
      def_to_non_copyable_cause{def_to_non_copyable_cause_arena, DEFAULT_DEF_CAP},
      type_ids{DEFAULT_DEF_CAP}, types{DEFAULT_TYPE_CAP},
      canonical_to_type_id(DEFAULT_CANONICAL_TYPE_VEC_CAP),
      canonical_type_table_arena{DEFAULT_CANONICAL_TYPE_ARENA_CAP},
      canonical_type_table(*this, canonical_type_table_arena, DEFAULT_CANONICAL_TT_CAP),
      generic_arg_ids{DEFAULT_GENERIC_ARG_VEC_CAP}, generic_args{DEFAULT_GENERIC_ARG_VEC_CAP},
      generic_args_arena{DEFAULT_CANONICAL_TYPE_ARENA_CAP},
      canonical_generic_args_id_to_def_id_map{DEFAULT_CANONICAL_GEN_ARGS_CAP},
      compt_args_arena{DEFAULT_ARENA_CAP},
      canonical_compt_args_id_to_exec_id_map{DEFAULT_CANONICAL_COMPT_ARGS_CAP},
      canonical_generic_args_to_first_instance{DEFAULT_CANONICAL_GEN_ARGS_CAP},
      generic_arg_id_slices{DEFAULT_CANONICAL_GEN_ARGS_CAP},
      canonical_generic_args_table_arena{DEFAULT_CANONICAL_GEN_ARGS_ARENA_CAP},
      canonical_compt_args_table{*this, canonical_generic_args_table_arena,
                                 DEFAULT_CANONICAL_GEN_ARGS_CAP},
      generic_param_ids(DEFAULT_CANONICAL_GEN_ARGS_CAP),
      generic_params(DEFAULT_CANONICAL_GEN_ARGS_CAP),
      def_to_gen_args_arena(DEFAULT_CANONICAL_GEN_ARGS_ARENA_CAP),
      def_to_gen_args(def_to_gen_args_arena, DEFAULT_CANONICAL_GEN_ARGS_CAP),
      cache_members_of_arena{DEFAULT_ARENA_CAP}, cached_statics_of_arena{DEFAULT_ARENA_CAP},
      cached_members_of{cache_members_of_arena, DEFAULT_DEF_CAP},
      cached_statics_of{cached_statics_of_arena, DEFAULT_DEF_CAP}, layouts{DEFAULT_TYPE_CAP},
      layout_ids{DEFAULT_TYPE_CAP}, canon_type_ids_to_layout_ids_arena{DEFAULT_ARENA_CAP},
      canon_type_ids_to_layout_ids{canon_type_ids_to_layout_ids_arena,
                                   DEFAULT_CANONICAL_TYPE_VEC_CAP},
      offsets{DEFAULT_DEF_CAP}, offset_slices{DEFAULT_DEF_CAP},
      def_id_to_offset_slice_arena{DEFAULT_ARENA_CAP},
      def_id_to_offset_slice{def_id_to_offset_slice_arena, DEFAULT_DEF_CAP},
      canon_tid_to_offset_slice_arena{DEFAULT_ARENA_CAP},
      canon_tid_to_offset_slice{canon_tid_to_offset_slice_arena, DEFAULT_CANONICAL_TYPE_VEC_CAP},
      canon_tid_to_drop_glue_arena{DEFAULT_ARENA_CAP},
      canon_tid_to_drop_glue{canon_tid_to_drop_glue_arena, DEFAULT_CANONICAL_TYPE_VEC_CAP},
      file_to_spans_to_scopes{DEFAULT_SCOPE_VEC_CAP}, deduction_steps{DEFAULT_TYPE_CAP},
      deduction_step_ids{DEFAULT_TYPE_CAP}, deduction_guides{DEFAULT_TYPE_CAP / 4},
      def_to_deduction_guides_arena{DEFAULT_ARENA_CAP / 4},
      def_to_deduction_guides{def_to_deduction_guides_arena, DEFAULT_TYPE_CAP / 4},
      symbol_to_leven_search{id_map_arena, MAX_LEVEN_SEARCHES},
      generic_def_to_resolving_cnt{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      instance_to_generic_def{id_map_arena, DEFAULT_DEF_SLICE_COUNT},
      instance_to_request{id_map_arena, DEFAULT_DEF_SLICE_COUNT}, diagnostics{DEFAULT_DIAG_NUM},
      diagnostics_used{DEFAULT_DIAG_NUM}, args{args},
      only_one_context_instance((instances == instances::one) && one_instance_status),
      register_spans{do_register_spans}, compact_diagnostics(args.flags[CLI_FLAG_COMPACT_DIAGS]),
      terse{args.flags[CLI_FLAG_TERSE]}, strict_syntax{args.flags[CLI_FLAG_STRICT_SYNTAX]},
      all_src_locs{args.flags[CLI_FLAG_ALL_SRC_LOCS]},
      warn_cyclic_imports{args.flags[CLI_FLAG_WARN_CYCLIC_IMPORT]},
      is_debug_build_{args.flags[CLI_FLAG_DEBUG]} {

    one_instance_status = false; // we exist now

    {
        llvm::LLVMContext llvm_ctx;
        const llvm::DataLayout dl{target().computeDataLayout()};
        pointer_size_bytes_ = dl.getPointerSize();
        register_size_bytes_ = pointer_size_bytes_;
        align_of_64_bit_types_ = dl.getABITypeAlign(llvm::Type::getInt64Ty(llvm_ctx)).value();
    }

    for (size_t i = 0; i < BUILTIN_TYPE_COUNT; ++i) {
        builtin_tids[i] = emplace_type(TypeBuiltin{.type = static_cast<builtin_type>(i)},
                                       Span::generated(), false);
        builtin_sids[i] = symbol_id(builtin_type_to_cstr(static_cast<builtin_type>(i)));
    }

    var_tid = emplace_type(TypeVar{}, Span::generated(), false);
    mut_var_tid = emplace_type(TypeVar{}, Span::generated(), false);

    // must be known before any file is read
    this->source_overlays.assign(source_overlays.begin(), source_overlays.end());

    // this may only fail in horribly malfored arguments in test cases
    assert(args.input_file_name);

    // get try to get root file, and allow checking cwd for it

    std::optional<std::filesystem::path> maybe_root_file
        = resolve_on_import_path(args.input_file_name, ".", &args);

    if (!maybe_root_file) {
        return;
    }

    static constexpr size_t STARTING_FUNCTION_CNT_APPROX = 0x100; // play it safe
    all_function_dids.reserve(STARTING_FUNCTION_CNT_APPROX);
    static constexpr size_t STARTING_STRUCT_STATIC_DID_CNT = 0x100; // ^^^
    static_struct_member_dids.reserve(STARTING_STRUCT_STATIC_DID_CNT);

    const std::filesystem::path& root_file = maybe_root_file.value();
    bear_dir = find_bear_dir(root_file);

    // this has to come first
    FileId root_id = provide_root_file(root_file.generic_string().c_str());

    // registers intrinsic pseudo source files
    register_intrinsic_files();
    // ^ for some odd reason the addition of this can make deeply
    // nested generics fail (see a15.br with that one long type even
    // longer)

    // parse all imports in parallel up front
    prefetch_import_graph(root_id);
    // search imports to build all asts
    this->explore_imports(root_id);
    // tally parser errors
    for (FileId id = files.rbegin_id(); id != files.rend_id(); --id) {
        File& f = files.at(id);
        const FileAst& ast = file_asts.at(f.ast_id);
        if (!has_flag(CLI_FLAG_PARSE_ONLY) && !file_is_intrinsic(id)) {
            FileAstVisitor visitor{*this, id};
            visitor.register_top_level_declarations();
        }
        this->note_cnt += ast.count_of_type(DIAG_TYPE_NOTE);
        this->warning_cnt += ast.count_of_type(DIAG_TYPE_WARNING);
        this->help_cnt += ast.count_of_type(DIAG_TYPE_HELP);
        this->fatal_error_cnt += ast.error_count();
    }
    if (has_flag(CLI_FLAG_PARSE_ONLY) || (strict_syntax && error_count())) {
        return;
    }

    // debug
    // std::cout << "Type: " << sizeof(Type) << '\n';
    // std::cout << "Exec: " << sizeof(Exec) << '\n';
    // std::cout << "Def: " << sizeof(Def) << '\n';

    DefVisitor def_vis{*this};
    def_vis.resolve_top_level_definitions();
    // ensure all functions are lowered
    for (size_t i = 0; i < all_function_dids.size(); i++) {
        if (!parent_requires_unmet(all_function_dids[i])) {
            def_vis.visit_as_independent(all_function_dids[i]);
        }
    }

    // ensure all static struct member dids are lowered, these are predominately generic
    for (size_t i = 0; i < static_struct_member_dids.size(); i++) {
        const DefId did = static_struct_member_dids[i];
        const auto prior_diag_cnt = diagnostic_count();
        def_vis.visit_as_independent(did);
        if (prior_diag_cnt < diagnostic_count()) {
            const OptId<DefId> maybe_gen_parent = try_generic_parent_for_def(did);
            if (maybe_gen_parent.has_value() && def(maybe_gen_parent.as_id()).holds<DefStruct>()) {
                const Def& d = def(maybe_gen_parent.as_id());
                const OptId<GenericArgIdSliceId> gen_args
                    = generic_args_for_def(maybe_gen_parent.as_id());
                if (gen_args.empty()) {
                    continue;
                }
                force_link_diagnostic(emplace_diagnostic(
                    d.span, diag_code::in_generic_instantiation_of_type, diag_type::note,
                    DiagnosticTypeAfterMessage{.tid = emplace_type(
                                                   TypeStruct{
                                                       .def_id = maybe_gen_parent.as_id(),
                                                       .gen_args_slice = gen_args,
                                                   },
                                                   span_for_gen_args(gen_args.as_id()), false)},
                    DiagnosticInfoNoPreview{}));
                force_link_diagnostic(emplace_diagnostic_with_message_value(
                    name_span_for_def(maybe_gen_parent.as_id()),
                    diag_code::declared_here_as_generic, diag_type::note,
                    DiagnosticSymbolBeforeMessage{.sid = d.name}));
            }
        }
    }

    if (warn_unused) {
        const llvm::SmallVector<OptId<DefId>> instance_for_def = instances_by_def();
        for (auto did = defs.begin_id(); did != defs.end_id(); ++did) {
            const auto diag_begin = static_cast<HirSize>(diagnostics.size());
            bool warned_unused = false;
            if (mention_state_of(did) == Def::mention_state::unused) {
                warned_unused = try_warn_unused(did);
            }
            if (!warned_unused) {
                // don't also warn mut here since being unused is worse, making this kinda redundant
                try_warn_unnecessarily_declared_mut(did);
            }
            if (diag_begin < static_cast<HirSize>(diagnostics.size())) {
                OptId<DefId> instance = requested_instance_of(did);
                if (instance.empty() && did.raw() < instance_for_def.size()) {
                    instance = instance_for_def[did.raw()];
                }
                record_instance_diags(instance, diag_begin);
            }
        }
    }

    // fairly important
    ensure_has_main_if_exe_build();

    attach_instantiation_notes();
}

OptId<DefId> Context::requested_instance_of(DefId did) const {
    if (instance_requests.empty()) {
        return {};
    }
    for (OptId<DefId> curr = did; curr.has_value(); curr = def(curr.as_id()).parent) {
        if (instance_to_request.contains(curr.as_id())) {
            return curr;
        }
    }
    return {};
}

SpanSolve Context::enter_solve(DefId did) {
    if (!register_spans) {
        return solve;
    }
    // anything within an instance is solved once per instance
    bool instance = false;
    for (OptId<DefId> curr = did; curr.has_value() && !instance; curr = def(curr.as_id()).parent) {
        instance = original_generic_def(curr.as_id()).has_value();
    }
    return std::exchange(solve, SpanSolve{.id = ++solve_cnt, .instance = instance});
}

Context::InstanceResolution Context::enter_instance_diags(DefId did) {
    const OptId<DefId> instance = requested_instance_of(did);
    active_instances.push_back(instance);
    return InstanceResolution{.instance = instance,
                              .diag_begin = static_cast<HirSize>(diagnostics.size()),
                              .def_begin = end_def_id().raw()};
}

void Context::exit_instance_diags(InstanceResolution res) {
    active_instances.pop_back();
    if (instance_requests.empty()) {
        return;
    }
    record_instance_diags(res.instance, res.diag_begin);
    const HirId def_end = end_def_id().raw();
    if (def_end > res.def_begin) {
        instance_def_ranges.push_back(
            InstanceDefRange{.instance = res.instance, .begin = res.def_begin, .end = def_end});
    }
}

void Context::record_instance_diags(OptId<DefId> instance, HirSize diag_begin) {
    const auto diag_end = static_cast<HirSize>(diagnostics.size());
    if (diag_end > diag_begin) {
        instance_diag_ranges.push_back(
            InstanceDiagRange{.instance = instance, .begin = diag_begin, .end = diag_end});
    }
}

llvm::SmallVector<OptId<DefId>> Context::instances_by_def() const {
    const HirId def_cnt = instance_def_ranges.empty() ? 0 : end_def_id().raw();
    llvm::SmallVector<OptId<DefId>> by_def(def_cnt);
    llvm::SmallVector<bool> assigned(def_cnt, false);
    for (const InstanceDefRange& range : instance_def_ranges) {
        for (HirId i = range.begin; i < range.end; ++i) {
            if (!assigned[i]) {
                assigned[i] = true;
                by_def[i] = range.instance;
            }
        }
    }
    return by_def;
}

const Context::InstanceRequest* Context::instance_request(DefId instance) const {
    const OptId<CountId> idx = instance_to_request.at(instance);
    if (idx.empty()) {
        return nullptr;
    }
    return &instance_requests[idx.as_id().raw() - 1];
}

FileId Context::request_origin(FileId request_file) const {
    if (active_instances.empty() || active_instances.back().empty()) {
        return request_file;
    }
    const InstanceRequest* request = instance_request(active_instances.back().as_id());
    return request ? request->origin : request_file;
}

void Context::suppress_instantiation_notes(DiagnosticId diag) {
    diags_without_instantiation_notes.push_back(diag);
}

void Context::attach_instantiation_notes() {
    if (instance_diag_ranges.empty()) {
        return;
    }
    const auto diag_cnt = static_cast<HirSize>(diagnostics.size());
    llvm::SmallVector<OptId<DefId>> instance_for_diag(diag_cnt);
    llvm::SmallVector<bool> assigned(diag_cnt, false);
    for (const InstanceDiagRange& range : instance_diag_ranges) {
        for (HirSize i = range.begin; i < range.end; ++i) {
            if (!assigned[i]) {
                assigned[i] = true;
                instance_for_diag[i] = range.instance;
            }
        }
    }
    for (const DiagnosticId diag : diags_without_instantiation_notes) {
        instance_for_diag[diag.raw() - 1] = OptId<DefId>{};
    }
    struct ChainNode;
    using NodeId = Id<ChainNode>;
    struct ChainNode {
        Span span;
        OptId<NodeId> next;
    };
    const auto overlaps = [](Span a, Span b) { return a.contained_in(b) || b.contained_in(a); };
    llvm::SmallVector<ChainNode> nodes;
    const auto node = [&](NodeId id) -> const ChainNode& { return nodes[id.raw() - 1]; };
    llvm::SmallVector<OptTombId<NodeId>> chain_of(end_def_id().raw(), OptTombId<NodeId>::tomb);
    llvm::SmallVector<DefId> pending;
    const auto chain_head = [&](DefId instance) {
        for (OptId<DefId> cur = instance;
             cur.has_value() && chain_of[cur.as_id().raw()].is_tomb();) {
            pending.push_back(cur.as_id());
            const InstanceRequest* req = instance_request(cur.as_id());
            cur = req ? req->requester : OptId<DefId>{};
        }
        while (!pending.empty()) {
            const DefId cur = pending.pop_back_val();
            const InstanceRequest* req = instance_request(cur);
            OptId<NodeId> head{};
            if (req) {
                if (req->requester.has_value()) {
                    head = chain_of[req->requester.as_id().raw()].as_opt();
                }
                if (req->span.has_value()) {
                    while (head.has_value()
                           && overlaps(node(head.as_id()).span, req->span.value())) {
                        head = node(head.as_id()).next;
                    }
                    nodes.push_back(ChainNode{req->span.value(), head});
                    head = NodeId{static_cast<HirId>(nodes.size())};
                }
            }
            chain_of[cur.raw()] = head;
        }
        return chain_of[instance.raw()].as_opt();
    };
    for (HirSize i = 0; i < diag_cnt; ++i) {
        if (instance_for_diag[i].empty()) {
            continue;
        }
        const DiagnosticId root{static_cast<HirId>(i + 1)};
        const Diagnostic& d = diagnostic(root);
        if (d.prev.has_value()) {
            continue;
        }
        DiagnosticId tail = root;
        while (diagnostic(tail).next.has_value()) {
            tail = diagnostic(tail).next.as_id();
        }
        for (OptId<NodeId> cur = chain_head(instance_for_diag[i].as_id()); cur.has_value();
             cur = node(cur.as_id()).next) {
            if (overlaps(node(cur.as_id()).span, diagnostic(tail).span)) {
                continue;
            }
            const DiagnosticId note = emplace_diagnostic(
                node(cur.as_id()).span, diag_code::in_generic_instantiation_requested_here,
                diag_type::note);
            link_diagnostic(tail, note);
            tail = note;
        }
    }
}

void Context::report_generic_inst_limit(Span span) {
    const auto d0
        = emplace_diagnostic(span, diag_code::circular_generic_instantiation, diag_type::error);
    const auto d1
        = emplace_diagnostic(span, diag_code::this_diag_has_been_reemitted_due_to_criticality,
                             diag_type::note, DiagnosticInfoNoPreview{});
    link_diagnostic(d0, d1);
    if (llvm::none_of(critical_diagnostics,
                      [&](DiagnosticId id) { return diagnostic(id).span == span; })) {
        critical_diagnostics.emplace_back(d0);
        critical_diagnostics.emplace_back(d1);
    }
}

DefId Context::outermost_generic_def(DefId generic_did) const {
    const OptId<DefId> instance = try_generic_parent_for_def(generic_did);
    if (instance.empty()) {
        return generic_did;
    }
    const OptId<DefId> parent_generic = instance_to_generic_def.at(instance.as_id());
    return parent_generic.has_value() ? outermost_generic_def(parent_generic.as_id()) : generic_did;
}

OptId<DefId> Context::enter_resolving(DefId did) {
    const OptId<DefId> instance = try_generic_parent_for_def(did);
    if (instance.empty()
        || (instance.as_id() != did
            && resol_state_of(instance.as_id()) == Def::resol_state::in_progress)) {
        return {};
    }
    OptId<DefId> generic_did = instance_to_generic_def.at(instance.as_id());
    if (generic_did.has_value()) {
        generic_did = outermost_generic_def(generic_did.as_id());
        const HirSize cnt = generic_def_to_resolving_cnt.at(generic_did.as_id()).raw();
        generic_def_to_resolving_cnt.insert(generic_did.as_id(), CountId{cnt + 1});
    }
    return generic_did;
}

void Context::exit_resolving(OptId<DefId> generic_did) {
    if (generic_did.has_value()) {
        const HirSize cnt = generic_def_to_resolving_cnt.at(generic_did.as_id()).raw();
        generic_def_to_resolving_cnt.insert(generic_did.as_id(), CountId{cnt - 1});
    }
}

bool Context::should_warn_as_unused(DefId did) const {
    const Def& def = this->def(did);
    return !starts_with_underscore(def.name) && !is_top_level(did) && !is_intrinsic(did);
}

bool Context::try_warn_unnecessarily_declared_mut(DefId did) {
    const Def& def = this->def(did);

    // no need to check || poisoned
    if (!def.holds<DefVariable>() || def.compt || def.abi == abi_lang::c) {
        return false;
    }

    const DefVariable var = def.as<DefVariable>();

    const bool never_mutated = mention_state_of(did) != Def::mention_state::used_and_mutated;

    const bool allows_needless_mut = var.allow_needless_mut;

    const Type ty = type(var.type_id);
    const bool is_ref = ty.holds<TypeRef>();
    const bool declared_mut = is_ref ? ref_is_mut(ty) : static_cast<bool>(ty.mut);
    const bool mut_via_alias = is_ref && types.at(var.type_id).holds<TypeDeftype>();

    if (declared_mut && never_mutated && !allows_needless_mut && !mut_via_alias) {
        DiagLinker dl{*this};

        const auto* node = def_ast_node(did);

        dl.link(emplace_diagnostic_with_message_value(
            node ? Span{*this, def.span.file_id, node->first} : ty.span,
            diag_code::is_declared_mut_but_is_never_mutated, diag_type::warning,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
        const TypeId replacement_tid
            = is_ref                    ? emplace_ref(ty.as<TypeRef>().decayed, false, ty.span)
              : ty.holds<TypeBuiltin>() ? type_for_builtin(ty.as<TypeBuiltin>().type)
                                        : emplace_type(ty.value, ty.span, false);
        dl.link(emplace_diagnostic(
            ty.span, diag_code::replace_with, diag_type::help,
            DiagnosticTypeAfterMessage{.tid = replacement_tid},
            DiagnosticSubCode{.sub_code = diag_code::remove_unneeded_mut_qualifier}));

        return true;
    }
    return false;
}

ExecId Context::mark_as_mutated(ExecId eid) {
    const auto maybe_did = try_def_for_exec(eid);
    if (maybe_did.empty()) {
        return eid;
    }
    promote_mention_state_of(maybe_did.as_id(), Def::mention_state::mutated);
    return eid;
}

void Context::do_warn_unused(DefId did) {
    const Def& def = this->def(did);
    DiagLinker dl{*this};
    const Span name_span = name_span_for_def(did);
    dl.link(emplace_diagnostic_with_message_value(name_span, diag_code::is_never_used,
                                                  diag_type::warning,
                                                  DiagnosticSymbolBeforeMessage{.sid = def.name}));
    // `self` defs maybe be generated variables made implicitly thru a `mt` method,
    // so just play it safe and don't try to help in this case since it would be
    // inaccurate to do so.
    if (def.name != symbol_id<"self">()) {
        Span remove_span = def.span;

        // do this walk cuz it's help for trimming trailing stuff (particularly in paramters)
        HirSize i{};
        while (char c = remove_span.safe_n_char_after_end(*this, i)) {
            if (c != ' ' && c != ',') {
                break;
            }
            ++i;
        }
        if (i != 0) {
            remove_span.extend_n(*this, i);
        }

        dl.link(
            emplace_diagnostic_with_message_value(remove_span, diag_code::remove, diag_type::help,
                                                  DiagnosticSymbolAfterMessage{.sid = def.name}));
        // also helpful if name_span didn't fallback to the def's span
        if (name_span != def.span) {
            std::string str{};
            str += '_';
            str += symbol(def.name);
            dl.link(emplace_diagnostic_with_message_value(
                name_span, diag_code::replace_with, diag_type::help,
                DiagnosticSymbolAfterMessage{.sid = symbol_id(str)}));
        }
    }
}

bool Context::try_warn_unused(DefId did) {
    if (should_warn_as_unused(did)) {
        do_warn_unused(did);
        return true;
    }
    return false;
}

bool Context::is_top_level(DefId did) const { return def(did).top_level; }

int Context::diagnostic_count() const noexcept {
    return static_cast<int>(fatal_error_cnt + normal_error_cnt + note_cnt + warning_cnt + help_cnt);
}

int Context::error_count() const noexcept {
    return static_cast<int>(this->fatal_error_cnt + this->normal_error_cnt);
}

int Context::warning_count() const noexcept { return static_cast<int>(warning_cnt); }
int Context::note_count() const noexcept { return static_cast<int>(note_cnt); }
int Context::help_count() const noexcept { return static_cast<int>(help_cnt); }

bool Context::compact_diagnostics_enabled() const noexcept { return compact_diagnostics; }

bool Context::has_flag(cli_flag_e flag) const noexcept { return args.flags[flag]; }

SymbolId Context::symbol_id(std::string_view sv) { return symbol_id(sv.data(), sv.length()); }
SymbolId Context::symbol_id(const token_t* tkn) { return symbol_id(tkn->start, tkn->len); }
SymbolId Context::symbol_id(const char* start, size_t len) {
    OptId<SymbolId> maybe_symbol = str_to_symbol_id_map.at({start, len});
    if (maybe_symbol.has_value()) {
        return maybe_symbol.as_id();
    }
    char* sym_data = this->symbol_storage_arena.alloc_as<char*>(len + 1); // +1 for null-term
    memcpy(sym_data, start, len);
    sym_data[len] = '\0'; // null-term

    // make sym
    SymbolId sym_id = this->symbols.emplace_and_get_id(std::string_view{sym_data, len});
    // register sym into map for future fast and cosistent access
    str_to_symbol_id_map.insert({sym_data, len}, sym_id);
    // give sym_id now that it's fully interned
    return sym_id;
}
SymbolId Context::concat_symbols(SymbolId sid1, SymbolId sid2) {
    std::string buf{};
    buf.reserve(1024); // decently large
    buf += symbol_id_to_cstr(sid1);
    buf += symbol_id_to_cstr(sid2);
    return symbol_id(buf);
}
SymbolId Context::symbol_id_for_identifier_tkn(const token_t* tkn) {
    assert(token_is_builtin_type_or_id(tkn->type));
    return symbol_id(tkn->start, tkn->len);
}

SymbolId Context::symbol_id(Span span) { return symbol_id(span.as_sv(*this)); }

static auto to_num(const char c) -> char { return static_cast<char>(c - 48); };
static auto is_oct_char(const char c) { return c >= '0' && c <= '7'; };
template <class OnBad>
static auto parse_oct(std::string_view oct_str, const char* start, OnBad& on_bad) -> char {
    int accum = 0;
    for (auto ch : oct_str) {
        accum = (accum * 8) + to_num(ch);
    }
    if (accum > 255) {
        // + 2 because of the leading "\0"
        on_bad(start, oct_str.size() + 2, diag_code::oversized_escape_sequence);
        return '0'; // don't prematurely null terminate cuz that's more bad
    }

    return static_cast<char>(accum);
};

static auto to_num_hex(const char c) -> char {
    switch (c) {
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
        return static_cast<char>(c - 48);
    case 'a':
    case 'b':
    case 'c':
    case 'd':
    case 'e':
    case 'f':
        return static_cast<char>(c - 87);
    case 'A':
    case 'B':
    case 'C':
    case 'D':
    case 'E':
    case 'F':
        return static_cast<char>(c - 55);
    default:
        return 0; // shouldn't happen
    }
};

static auto is_hex_char(const char c) {
    switch (c) {
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
    case 'a':
    case 'b':
    case 'c':
    case 'd':
    case 'e':
    case 'f':
    case 'A':
    case 'B':
    case 'C':
    case 'D':
    case 'E':
    case 'F':
        return true;
    default:
        return false;
    }
};

template <class OnBad>
static auto parse_hex(std::string_view hex_str, const char* start, OnBad& on_bad) -> char {
    int accum = 0;
    for (auto ch : hex_str) {
        accum = (accum * 16) + to_num_hex(ch);
    }
    if (accum > 255) {
        // + 2 because of the leading "\x"
        on_bad(start, hex_str.size() + 2, diag_code::oversized_escape_sequence);
        return '0'; // don't prematurely null terminate cuz that's more bad
    }

    return static_cast<char>(accum);
};

[[nodiscard]] bool Context::starts_with_underscore(SymbolId sid) const {
    const std::string_view str = symbol(sid);
    if (str.empty()) {
        return false;
    }
    return str[0] == '_';
}

[[nodiscard]] std::string Context::symbol_id_slice_to_string(IdSlice<SymbolId> sid_slice) const {
    std::string str;
    for (const auto sidx : sid_slice) {
        str += symbol(symbol_id(sidx));
        if (sidx != sid_slice.last_elem()) {
            str += "..";
        }
    }
    return str;
}

/// decodes escapes, calling `on_bad` for each bad one
template <class OnBad> static std::string decode_str_lit(const token_t* tkn, OnBad&& on_bad) {
    assert(tkn->type == TOK_STR_LIT);
    const char* start = tkn->start + 1; // cuz we don't want opening quote
    const auto len = tkn->len - 2;      // cuz minus both quotes
    std::string temp{};

    for (auto i = 0uz; i < len; ++i) {
        char c = start[i];
        if (c == '\\' && i + 1 >= len) {
            on_bad(start, 1, diag_code::invalid_escape_sequence);
        } else if (c == '\\') {
            switch (start[i + 1]) {
            case '0':
                // this means we're octal
                if (i + 2 < len && is_oct_char(start[i + 2])) {
                    const char* oct_lit_start = start + i;
                    i += 2; // leading "\0" in octal
                    std::string oct_str{};
                    while (i < len && is_oct_char(start[i])) {
                        oct_str += start[i];
                        ++i;
                    }
                    --i;
                    c = parse_oct(oct_str, oct_lit_start, on_bad);
                } else {
                    c = '\0';
                    ++i;
                }
                break;
            case 'n':
                c = '\n';
                ++i;
                break;
            case 'r':
                c = '\r';
                ++i;
                break;
            case 't':
                c = '\t';
                ++i;
                break;
            case 'a':
                c = '\a';
                ++i;
                break;
            case 'b':
                c = '\b';
                ++i;
                break;
            case 'f':
                c = '\f';
                ++i;
                break;
            case 'v':
                c = '\v';
                ++i;
                break;
            case '"':
                c = '"';
                ++i;
                break;
            case '\'':
                c = '\'';
                ++i;
                break;
            case '\\':
                c = '\\';
                ++i;
                break;
            case 'x': {
                // this means we're hex
                if (i + 2 < len && is_hex_char(start[i + 2])) {
                    const char* hex_lit_start = start + i;
                    i += 2; // leading "\x" in hex
                    std::string hex_str{};
                    while (i < len && is_hex_char(start[i])) {
                        hex_str += start[i];
                        ++i;
                    }
                    --i;
                    c = parse_hex(hex_str, hex_lit_start, on_bad);
                } else {
                    on_bad(start + i, 2, diag_code::invalid_escape_sequence);
                    ++i; // eats the x
                }
                break;
            }
            default: {
                on_bad(start + i, 2, diag_code::invalid_escape_sequence);
                break;
            }
            }
            temp += c;
        } else {
            temp += c;
        }
    }
    return temp;
}

SymbolId Context::symbol_id_for_str_lit_tkn(const token_t* tkn, FileId fid) {
    return symbol_id(decode_str_lit(tkn, [&](const char* start, size_t len, diag_code code) {
        token_t bad = *tkn;
        bad.start = start;
        bad.len = len;
        emplace_diagnostic(Span{*this, fid, &bad}, code, diag_type::error);
    }));
}

FileId Context::provide_root_file(const char* file_name) {
    SymbolId path_symbol = symbol_id(file_name, strlen(file_name));
    FileId file_id = file(path_symbol);
    return file_id;
}

FileId Context::file(SymbolId path_symbol, bool no_warn) {
    // check if file has already been requested
    OptId<FileId> maybe_file_id = symbol_id_to_file_id_map.at(path_symbol);
    if (maybe_file_id.has_value()) {
        return maybe_file_id.as_id();
    }
    FileAstId ast_id{};
    if (const auto it = prefetched_asts.find(symbol(path_symbol));
        !no_warn && it != prefetched_asts.end() && it->second.has_value()) {
        // already parsed ahead
        ast_id = this->file_asts.emplace_and_get_id(std::move(*it->second));
        it->second.reset();
    } else {
        // ****************** all lexing and parsing done in these two lines
        const char* maybe_overlay_src = try_overlay_src_for(path_symbol);
        ast_id = maybe_overlay_src
                     ? this->file_asts.emplace_and_get_id(symbol_id_to_cstr(path_symbol),
                                                          maybe_overlay_src, no_warn)
                     : this->file_asts.emplace_and_get_id(symbol_id_to_cstr(path_symbol), no_warn);
        // ^^^^^^^^^^^^^^^^^^
    }
    FileId file_id = this->files.emplace_and_get_id(path_symbol, ast_id);
    // store this mapping for future detection
    this->symbol_id_to_file_id_map.insert(path_symbol, file_id);
    // bump necessary things that are track id-wise for files
    importee_to_importers.bump();
    importer_to_importees.bump();
    file_to_diagnostics.bump();
    file_to_generic_inst_cnts.bump();
    file_to_spans_to_scopes.bump();
    return file_id;
}

FileId Context::file_intrinsic(SymbolId name, const char* string_literal_src, bool no_warn) {
    // check if file has already been requested
    OptId<FileId> maybe_file_id = symbol_id_to_file_id_map.at(name);
    if (maybe_file_id.has_value()) {
        return maybe_file_id.as_id();
    }
    // ****************** all lexing and parsing done in this one line
    FileAstId ast_id
        = this->file_asts.emplace_and_get_id(symbol_id_to_cstr(name), string_literal_src, no_warn);
    // ^^^^^^^^^^^^^^^^^^
    FileId file_id = this->files.emplace_and_get_id(name, ast_id);
    // store this mapping for future detection
    this->symbol_id_to_file_id_map.insert(name, file_id);

    // record this as an intrinsic file
    intrinsic_files.insert(name);

    // bump necessary things that are track id-wise for files
    importee_to_importers.bump();
    importer_to_importees.bump();
    file_to_diagnostics.bump();
    file_to_generic_inst_cnts.bump();
    file_to_spans_to_scopes.bump();
    return file_id;
}

bool Context::file_is_intrinsic(FileId fid) const {
    return intrinsic_files.contains(files.at(fid).path);
}

bool Context::is_intrinsic(DefId did) const {
    const auto& span = def(did).span;
    if (span.is_generated()) {
        return false;
    }
    return file_is_intrinsic(span.file_id);
}

#ifndef _WIN32             // which has it in <stdlib.h>
extern "C" char** environ; // NOLINT
#endif

/// the `TargetOS` field for the target
static std::string_view target_os_name(const llvm::Triple& triple) {
    return triple.isOSLinux()                          ? "Linux"
           : triple.isMacOSX()                         ? "MacOS"
           : triple.isOSWindows()                      ? "Windows"
           : triple.isOSFreeBSD()                      ? "FreeBSD"
           : triple.getOS() == llvm::Triple::UnknownOS ? "None"
                                                       : "Other";
}

/// the `TargetArch` field for the target
static std::string_view target_arch_name(const llvm::Triple& triple) {
    return triple.isX86_32()                          ? "X86"
           : triple.isX86_64()                        ? "X86_64"
           : triple.isARM() || triple.isThumb()       ? "Arm"
           : triple.isAArch64()                       ? "Arm64"
           : triple.isRISCV32()                       ? "RiscV32"
           : triple.isRISCV64()                       ? "RiscV64"
           : triple.getArch() == llvm::Triple::wasm32 ? "Wasm32"
           : triple.getArch() == llvm::Triple::wasm64 ? "Wasm64"
                                                      : "Other";
}

void Context::register_intrinsic_files() {
    const char* intrinsic_src = R"(
deftype char = u8;

struct Range<T> {
    T start;
    T end;
}
mod std {
use Range;
}

contract Default {
    fn default() -> Self;
}
fn default_destruct<T>(&mut T _) {;}
fn struct_default<T>() -> T => T{}
mod std {
use default_destruct;
use struct_default;
use Default;
// what a struct gets when `{}` is legal for it
hid struct ImplicitDefault { compt var default = std..struct_default::Self; }
}
contract Default for u8 { fn default() -> Self => 0 }
contract Default for i8 { fn default() -> Self => 0 }
contract Default for u16 { fn default() -> Self => 0 }
contract Default for i16 { fn default() -> Self => 0 }
contract Default for u32 { fn default() -> Self => 0 }
contract Default for i32 { fn default() -> Self => 0 }
contract Default for u64 { fn default() -> Self => 0 }
contract Default for i64 { fn default() -> Self => 0 }
contract Default for f32 { fn default() -> Self => 0.0 }
contract Default for f64 { fn default() -> Self => 0.0 }
contract Default for bool { fn default() -> Self => false }
contract Default for str { fn default() -> Self => "" }

/// an explicit copy, for types that own something or are costly to copy
contract Clone {
    mt clone() -> Self;
}
mod std {
use Clone;
}
contract Clone for u8 { mt clone() -> Self => self }
contract Clone for i8 { mt clone() -> Self => self }
contract Clone for u16 { mt clone() -> Self => self }
contract Clone for i16 { mt clone() -> Self => self }
contract Clone for u32 { mt clone() -> Self => self }
contract Clone for i32 { mt clone() -> Self => self }
contract Clone for u64 { mt clone() -> Self => self }
contract Clone for i64 { mt clone() -> Self => self }
contract Clone for f32 { mt clone() -> Self => self }
contract Clone for f64 { mt clone() -> Self => self }
contract Clone for bool { mt clone() -> Self => self }
contract Clone for str { mt clone() -> Self => self }

contract Equal {
    mt equals(&Self other) -> bool;
}
mod std {
use Equal;
}
contract Equal for u8 { mt equals(&Self other) -> bool => self == other }
contract Equal for i8 { mt equals(&Self other) -> bool => self == other }
contract Equal for u16 { mt equals(&Self other) -> bool => self == other }
contract Equal for i16 { mt equals(&Self other) -> bool => self == other }
contract Equal for u32 { mt equals(&Self other) -> bool => self == other }
contract Equal for i32 { mt equals(&Self other) -> bool => self == other }
contract Equal for u64 { mt equals(&Self other) -> bool => self == other }
contract Equal for i64 { mt equals(&Self other) -> bool => self == other }
contract Equal for f32 { mt equals(&Self other) -> bool => self == other }
contract Equal for f64 { mt equals(&Self other) -> bool => self == other }
contract Equal for bool { mt equals(&Self other) -> bool => self == other }
contract Equal for str { mt equals(&Self other) -> bool => self == other }

contract From<T> {
    fn from(T val) -> Self;
}
contract Into<T> requires @has_contract(T, From<Self>);
mod std {
use From;
use Into;
}

contract Destruct {
    mt mut destruct();
}
fn drop<T>(T t) { 
    &var _ = &t; 
}
contract Copy requires !@has_contract(Self, Destruct);
mod std {
use Destruct;
use drop;
use Copy;
}

mod std {
use usize;
use isize;
}
variant Opt<T> {
    implicit Some(T t),
    None,

    fn force(Self self) -> T => match(self) {
        Some(T t) => @forward(t),
        None => @panic("forced a None"),
    };
}
variant Res<T, E = void> {
    Ok(T t),
    Err(E e),

    fn force(Self self) -> T => match(self) {
        Ok(T t) => @forward(t),
        Err(var _) => @panic("forced an Err"),
    };
}
mod std {
use Opt;
use Opt..Some;
use Opt..None;
use Res;
use Res..Ok;
use Res..Err;
}

contract Iterator<T> {
    deftype Held = T;
    mt mut next() -> Opt<T>;
}
contract Iter<T> requires @has_contract(I, Iterator<&T>) {
    deftype I;
    mt iter() -> I;
}
contract IterMut<T> requires @has_contract(I, Iterator<&mut T>) {
    deftype I;
    mt mut iter_mut() -> I;
}
contract IntoIter<T> requires @has_contract(I, Iterator<T>) {
    deftype I;
    fn into_iter(Self self) -> I;
}
mod std {
use Iterator;
use Iter;
use IterMut;
use IntoIter;
}
contract Callable<A, R> {
    deftype ParamsType = A;
    deftype ReturnType = R;
    mt mut invoke(A... args) -> R;
}
mod std {
use Callable;
}
contract Plus {
    mt plus(&Self other) -> Self;
}
mod std {
    use Plus;
}
struct BasicError {
    str what;
}
mod std {
    use BasicError;
}
        )";
    file_intrinsic(symbol_id<"intrinsic">(), intrinsic_src);
    const SymbolId target_src = symbol_id(std::format(
        R"(
deftype usize = {};
deftype isize = {};

mod std {{
mod target {{
    variant TargetOS {{
        Linux,
        MacOS,
        Windows,
        FreeBSD,
        /// no os, i.e. bare metal
        None,
        /// an os not listed here
        Other,
    }}
    /// the os being compiled for
    compt TargetOS OS = TargetOS..{};

    variant TargetArch {{
        X86,
        X86_64,
        Arm,
        Arm64,
        RiscV32,
        RiscV64,
        Wasm32,
        Wasm64,
        /// an arch not listed here
        Other,
    }}
    /// the arch being compiled for
    compt TargetArch ARCH = TargetArch..{};
}}
/// from `-D` and `--forward-env`
mod env {{}}
}}
        )",
        builtin_type_to_cstr(builtin_usize_type()), builtin_type_to_cstr(builtin_isize_type()),
        target_os_name(target()), target_arch_name(target())));
    file_intrinsic(symbol_id<"intrinsic_target">(), symbol_id_to_cstr(target_src));

    if (has_flag(CLI_FLAG_PARSE_ONLY)) {
        return;
    }
    for (FileId id = files.begin_id(); id != files.end_id(); ++id) {
        if (file_is_intrinsic(id)) {
            FileAstVisitor{*this, id}.register_top_level_declarations();
        }
    }
    register_env_vars();
    implicit_default = look_up_scoped_variable_bypassing_visibility(
        root_scope(),
        freeze_id_vec(llvm::SmallVector<SymbolId, 3>{
            symbol_id<"std">(), symbol_id<"ImplicitDefault">(), symbol_id<"default">()}));
}

void Context::register_env_vars() {
    const auto look_up_mod = [this](ScopeId in, SymbolId name) {
        return Scope::look_up_local_namespace(*this, in, name).as_id();
    };
    const DefId std_did = look_up_mod(root_scope(), symbol_id<"std">());
    const DefId env_did = look_up_mod(def(std_did).as<DefModule>().scope, symbol_id<"env">());
    const ScopeId env_scope = def(env_did).as<DefModule>().scope;

    // the first to define a name wins
    const auto define = [&](std::string_view entry) {
        const size_t name_len = std::min(entry.find('='), entry.size());
        const SymbolId name = symbol_id(entry.substr(0, name_len));
        if (look_up_local_variable(env_scope, name).has_value()) {
            return;
        }
        const std::string_view value = entry.substr(std::min(name_len + 1, entry.size()));
        const DefId did
            = register_compt_def(name, Span::generated(), env_did,
                                 DefVariable{.type_id = type_for_builtin(builtin_type::str),
                                             .compt_value = emplace_compt_exec(
                                                 ExecConst{symbol_id(value)}, Span::generated())});
        insert_variable(env_scope, name, did);
    };

    for (size_t i = args.define_cnt; i-- > 0;) {
        define(args.defines[i]);
    }
    if (!has_flag(CLI_FLAG_FORWARD_ENV)) {
        return;
    }
    for (char** entry = environ; entry && *entry; ++entry) {
        // the environment may have names that code can't
        if (is_valid_define_name(*entry, std::strcspn(*entry, "="))) {
            define(*entry);
        }
    }
}

void Context::register_implicit_default(DefId struct_did, ScopeId scope) {
    const SymbolId name = symbol_id<"default">();
    if (implicit_default.empty() || look_up_local_variable(scope, name).has_value()) {
        return;
    }
    const DefId did
        = register_top_level_def(name, true, true, true, false, def(implicit_default.as_id()).span,
                                 def_ast_node(implicit_default.as_id()), struct_did);
    promote_mention_state_of(did, Def::mention_state::used);
    insert_variable(scope, name, did);
}

bool Context::is_implicit_default(DefId did) const {
    return implicit_default.has_value()
           && def_ast_node(did) == def_ast_node(implicit_default.as_id());
}

FileId Context::file(std::filesystem::path& path, bool no_warn) {
    SymbolId symbol = symbol_id(path.generic_string());
    return file(symbol, no_warn);
}
const char* Context::try_overlay_src_for(SymbolId path) const {
    return try_overlay_src_for(symbol(path));
}

const char* Context::try_overlay_src_for(std::string_view path) const {
    for (const SourceOverlay& overlay : source_overlays) {
        if (overlay.path == path) {
            return overlay.src;
        }
    }
    return nullptr;
}

const char* Context::symbol_id_to_cstr(SymbolId id) const {
    return this->symbols.at(id).sv().data();
}

std::string_view Context::symbol(SymbolId id) const { return this->symbols.at(id).sv(); }

/**
 * updates the slice storing the importers for an importee
 */
void Context::register_importer(FileId importee, FileId importer) {
    importee_to_importers.at(importee).emplace_back(importer);
}

void Context::report_cycle(llvm::SmallVectorImpl<FileId>& import_stack,
                           const ast_expr_t* import_path) {
    // gonna be imported in the previous thing, so top of import stack
    FileId imported_in = import_stack[import_stack.size() - 1];
    emplace_diagnostic(Span{*this, imported_in, import_path}, diag_code::cyclical_import,
                       diag_type::warning, DiagnosticImportStack{freeze_id_vec(import_stack)});
}
void Context::explore_imports(FileId root_id) {
    llvm::SmallVector<FileId> import_stack{};
    import_stack.push_back(root_id);
    explore_imports(root_id, import_stack, nullptr);
}

void Context::explore_imports(FileId importer_file_id, llvm::SmallVectorImpl<FileId>& import_stack,
                              const ast_expr_t* import_path) {
    auto& file = files.at(importer_file_id);

    // angry base case, guard circularity
    if (file.load_state == file_import_state::in_progress) {
        // safe to take id because a circularity is only possible if a prev id exists

        if (warn_cyclic_imports) {
            report_cycle(import_stack, import_path);
        }

        return;
    }
    // happy base case
    if (file.load_state == file_import_state::done) {
        return;
    }

    const FileAst& root_ast = this->file_asts.at(this->files.at(importer_file_id).ast_id);
    const ast_stmt* root = root_ast.root();
    if (!root) {
        ERR("ast.root() == nullptr");
        return;
    }

    // register this file as in progress to track potential circularity
    file.load_state = file_import_state::in_progress;

    // for tracking importees
    llvm::SmallVector<FileId> importees;

    for (size_t i = 0; i < root->stmt.file.stmts.len; i++) {
        const ast_stmt* curr = root->stmt.file.stmts.start[i];
        if (curr->type != AST_STMT_IMPORT) {
            continue;
        }
        const OptId<SymbolId> maybe_path
            = resolve_import_path(importer_file_id, curr->stmt.import.path);
        if (maybe_path.empty()) {
            continue;
        }
        FileId importee_file_id = this->file(maybe_path.as_id());
        // add importee to vec
        importees.emplace_back(importee_file_id);

        // add to reverse dependency list
        this->register_importer(importee_file_id, importer_file_id);

        // recursively traverse
        import_stack.push_back(importer_file_id);
        this->explore_imports(importee_file_id, import_stack, curr->stmt.import.path);
        import_stack.pop_back();
    }

    // set forward dependency list
    auto importer_to_importees_slice = freeze_id_vec(importees);

    importer_to_importees.at(importer_file_id) = importer_to_importees_slice;

    file.load_state = file_import_state::done;
}

void Context::try_print_info() {

    // 1. try print out ast-wise information (token tables, pretty-printing)
    for (auto fid = files.begin_id(); fid != files.end_id(); fid++) {
        // print info if this is not intrinsic
        if (!intrinsic_files.contains(files.at(fid).path)) {
            ast(fid).try_print_info(args);
        }
    }
    // 2. print more info:
    if (has_flag(CLI_FLAG_FILE_GRAPH)) {
        std::cout << ansi_bold_reset() << "all files" << '(' << files.size() << ')' << ":"
                  << ansi_reset() << '\n';
        for (FileId curr = files.begin_id(); curr != files.end_id(); ++curr) {

            if (!intrinsic_files.contains(files.at(curr).path)) {
                continue; // don't print intrinsic
            }

            const FileAst& ast = file_asts.at(files.at(curr).ast_id);

            std::cout << ansi_bold_reset() << '[' << curr.raw() << "] " << ast.file_name();
            const auto list = importer_to_importees.at(
                symbol_id_to_file_id_map.at(files.at(curr).path).as_id());

            if (list.len() != 0) {
                std::cout << ": ";
            }
            for (auto imp = list.first(); imp != list.end(); ++imp) {
                if (imp.raw() == 0) {
                    continue;
                }
                FileId importee = file_ids.at(imp); // file_ids.cat(imp);
                std::cout << '[' << importee.raw() << "] "
                          << symbol_id_to_cstr(files.at(importee).path);
                // do this check to avoid trailing comma
                if (imp.raw() != list.end().raw() - 1) {
                    std::cout << ", ";
                }
            }
            std::cout << ansi_reset() << "\n";
        }
    }
    if (has_flag(CLI_FLAG_DUMP_HIR)) {
        std::cout << ansi_bold_magenta() << "============== HIR dump =============\n"
                  << ansi_reset();
        std::cout << scope_to_string(*this, root_scope());
        std::cout << '\n';

        std::cout << ansi_bold_cyan() << "=== Contract implementations ===\n" << ansi_reset();
        for (const auto did : contract_impl_dids) {
            if (def(did).holds<DefContractImpl>()) {
                std::cout << def_to_string(*this, did) << '\n';
            }
        }
        std::cout << ansi_bold_cyan() << "^^^ Contract implementations ^^^\n" << ansi_reset();

        std::cout << ansi_bold_cyan() << "=== Instatiated generic functions ===\n" << ansi_reset();
        // print all generic functions (these aren't inside of scopes!)
        for (const auto did : all_function_dids) {
            const auto& fn_def = def(did);
            if (fn_def.holds<DefFunction>()
                && fn_def.as<DefFunction>().maybe_generic_args.has_value()) {
                std::cout << def_to_string(*this, did);
                std::cout << '\n';
            }
        }
        std::cout << ansi_bold_cyan() << "^^^ Instatiated generic functions ^^^\n" << ansi_reset();
        std::cout << ansi_bold_cyan() << "=== Drop glue ===\n" << ansi_reset();
        for (const auto did : all_function_dids) {
            if (def(did).holds<DefFunction>() && def(did).as<DefFunction>().drop_glue) {
                std::cout << def_to_string(*this, did) << '\n';
            }
        }
        std::cout << ansi_bold_cyan() << "^^^ Drop glue ^^^\n" << ansi_reset();
        std::cout << ansi_bold_magenta() << "^^^^^^^^^^^^^^ HIR dump ^^^^^^^^^^^^^\n"
                  << ansi_reset();
    }
    // 3. print diagnostics last (so always seen first in terminal)
    if (!has_flag(CLI_FLAG_SILENT)) {
        DataArena printed_arena{DEFAULT_ARENA_CAP};
        DiagnosticHashSet printed{*this, printed_arena};
        // go thru each file ast to print info
        for (auto fid = files.begin_id(); fid != files.end_id(); fid++) {
            const FileAst& curr_ast = ast(fid);
            // 1. print parse-time errors (ast-wise errors)
            curr_ast.print_all_errors(compact_diagnostics_enabled());
            // 2. print diagnostics (semantic/non-grammatical errors)
            for (const auto d : file_to_diagnostics.at(fid)) {
                DiagnosticId head = d;
                while (diagnostic(head).prev.has_value()) {
                    head = diagnostic(head).prev.as_id();
                }
                if (diagnostics_used.at(head) || !printed.insert(head)) {
                    print_diagnostic(d);
                    continue;
                }
                for (OptId<DiagnosticId> curr = head; curr.has_value();
                     curr = diagnostic(curr.as_id()).next) {
                    diagnostics_used.at(curr.as_id()) = true;
                    ++duplicate_diag_cnts[static_cast<size_t>(diagnostic(curr.as_id()).type)];
                }
            }
        }

        // print these again at the end.
        // currently, this is only used for generic explosion, so it's nice to see this at the end
        // instead of having to sift through the exploded diagnostics
        for (auto d : critical_diagnostics) {
            force_print_diagnostic(d);
        }
    }
    // release printer's internal state
    pretty_printer_reset();
}

void Context::print_diagnostics_summary() {
    if (!has_flag(CLI_FLAG_SILENT)) {
        auto errors = error_count() - duplicate_diag_cnts[static_cast<size_t>(diag_type::error)];
        if (errors == 1) {
            puts("1 error generated.");
        } else if (errors != 0) {
            printf("%d errors generated.\n", errors);
        }
        auto warnings
            = warning_count() - duplicate_diag_cnts[static_cast<size_t>(diag_type::warning)];
        if (warnings == 1) {
            puts("1 warning generated.");
        } else if (warnings != 0) {
            printf("%d warnings generated.\n", warnings);
        }
        auto notes = note_count() - duplicate_diag_cnts[static_cast<size_t>(diag_type::note)];
        if (notes == 1) {
            puts("1 note generated.");
        } else if (notes != 0) {
            printf("%d notes generated.\n", notes);
        }
        auto helps = help_count() - duplicate_diag_cnts[static_cast<size_t>(diag_type::help)];
        if (helps == 1) {
            puts("1 tip generated.");
        } else if (helps != 0) {
            printf("%d tips generated.\n", helps);
        }
    }
    if (this->diagnostic_count() != 0) {
        if (!has_flag(CLI_FLAG_SILENT)) {
            printf("compilation %s: %s'%s'\n%s", error_count() > 0 ? "terminated" : "continued",
                   ansi_bold_reset(), symbol_id_to_cstr(files.at(FileId{1}).path), ansi_reset());
        }
    }
}

const char* Context::file_name(FileId id) const { return symbol_id_to_cstr(files.at(id).path); }

OptId<FileId> Context::file_id_for_path(std::string_view path) const {
    const std::string generic_path = std::filesystem::path(path).generic_string();
    for (FileId fid = files.begin_id(); fid != files.end_id(); ++fid) {
        if (symbol(files.at(fid).path) == generic_path) {
            return fid;
        }
    }
    return OptId<FileId>{};
}

std::vector<std::filesystem::path> Context::import_dirs_for(FileId importer_id) const {
    return import_search_dirs(
        std::filesystem::path(symbol(files.at(importer_id).path)).parent_path(), &args, bear_dir);
}

static bool is_str_lit(const ast_expr_t* expr) {
    return expr->type == AST_EXPR_LITERAL && expr->expr.literal.tkn->type == TOK_STR_LIT;
}

OptId<SymbolId> Context::solve_import_path(FileId importer_id, const ast_expr_t* path) {
    if (is_str_lit(path)) {
        return symbol_id_for_str_lit_tkn(path->expr.literal.tkn, importer_id);
    }
    if (has_flag(CLI_FLAG_PARSE_ONLY)) {
        return {}; // there's nothing to solve with
    }
    const auto prior_diag_cnt = diagnostic_count();
    const auto prior_err_cnt = error_count();
    DefVisitor def_visitor{*this};
    const OptId<ExecId> maybe_eid = ComptExprSolver{def_visitor}.solve_expr(
        importer_id, get_or_make_root_scope(), path, type_for_builtin(builtin_type::str));
    if (diagnostic_count() > prior_diag_cnt) {
        force_link_diagnostic(emplace_diagnostic(
            Span{*this, importer_id, path}, diag_code::imports_are_solved_before_other_declarations,
            diag_type::note, DiagnosticInfoNoPreview{}));
    }
    if (maybe_eid.empty() || error_count() > prior_err_cnt) {
        return {};
    }
    return exec(maybe_eid.as_id()).as<ExecConst>().as<SymbolId>();
}

OptId<SymbolId> Context::resolve_import_path(FileId importer_id, const ast_expr_t* path_expr) {
    if (const auto it = prefetched_import_paths.find(path_expr);
        it != prefetched_import_paths.end()) {
        return it->second.empty() ? OptId<SymbolId>{} : symbol_id(it->second);
    }
    const OptId<SymbolId> maybe_solved = solve_import_path(importer_id, path_expr);
    if (maybe_solved.empty()) {
        return {};
    }
    const char* path = symbol_id_to_cstr(maybe_solved.as_id());

    const std::filesystem::path importer_dir
        = std::filesystem::path(symbol_id_to_cstr(files.at(importer_id).path)).parent_path();

    // DNE guard
    auto maybe_path = resolve_on_import_path(path, importer_dir, &this->args, bear_dir);
    if (!maybe_path.has_value()) {
        const Span span{*this, importer_id, path_expr};
        const auto d0 = emplace_diagnostic(span, diag_code::imported_file_dne, diag_type::error);
        if (!is_str_lit(path_expr)) {
            link_diagnostic(
                d0, emplace_diagnostic(span, diag_code::import_path_is_colon, diag_type::note,
                                       DiagnosticSymbolAfterMessage{.sid = maybe_solved.as_id()},
                                       DiagnosticInfoNoPreview{}));
        }
        return {};
    }
    return symbol_id(maybe_path.value().generic_string());
}

std::optional<std::filesystem::path>
Context::try_resolve_import_lit(const token_t* path_tkn, std::string_view importer) const {
    bool bad = false;
    const std::string name
        = decode_str_lit(path_tkn, [&bad](const char*, size_t, diag_code) { bad = true; });
    if (bad) {
        return std::nullopt;
    }
    return resolve_on_import_path(name, std::filesystem::path(importer).parent_path(), &args,
                                  bear_dir);
}

std::optional<std::filesystem::path> Context::imported_file_at(FileId fid, size_t offset) const {
    const ast_stmt_t* root = ast(fid).root();
    if (!root) {
        return std::nullopt;
    }
    const char* at = ast(fid).buffer() + offset;
    for (size_t i = 0; i < root->stmt.file.stmts.len; i++) {
        const ast_stmt_t* curr = root->stmt.file.stmts.start[i];
        if (curr->type != AST_STMT_IMPORT) {
            continue;
        }
        for (const token_t* tkn = curr->first; tkn <= curr->last; ++tkn) {
            if (tkn->type == TOK_STR_LIT && at >= tkn->start && at < tkn->start + tkn->len) {
                return try_resolve_import_lit(tkn, symbol(files.at(fid).path));
            }
        }
    }
    return std::nullopt;
}

Context::ImportPaths Context::import_paths_of(const FileAst& ast, std::string_view path,
                                              std::vector<const ast_expr_t*>& unsolved) const {
    ImportPaths paths{};
    const ast_stmt* root = ast.root();
    if (!root) {
        return paths;
    }
    for (size_t i = 0; i < root->stmt.file.stmts.len; i++) {
        const ast_stmt* curr = root->stmt.file.stmts.start[i];
        if (curr->type != AST_STMT_IMPORT) {
            continue;
        }
        const ast_expr_t* path_expr = curr->stmt.import.path;
        if (!is_str_lit(path_expr)) {
            unsolved.push_back(path_expr);
            continue;
        }
        if (auto resolved = try_resolve_import_lit(path_expr->expr.literal.tkn, path)) {
            paths.emplace_back(path_expr, resolved->generic_string());
        }
    }
    return paths;
}

void Context::prefetch_import_graph(FileId root_id) {
    using Entry = llvm::StringMapEntry<std::optional<FileAst>>;
    // already registered, so skipped
    llvm::StringSet<> loaded{};
    for (FileId fid = files.begin_id(); fid != files.end_id(); ++fid) {
        loaded.insert(symbol(files.at(fid).path));
    }

    std::mutex mutex;
    std::condition_variable cv;
    llvm::SmallVector<Entry*> queue{};
    // importer path -> its unsolved import paths, ordered so that solving is deterministic
    std::map<std::string, std::vector<const ast_expr_t*>, std::less<>> all_unsolved{};
    size_t in_flight = 0;
    // includes this thread
    size_t idle = 1;
    llvm::SmallVector<llvm::thread> threads{};
    // this thread works too
    const size_t max_threads = args.flags[CLI_FLAG_SINGLE_THREAD]
                                   ? 0
                                   : std::max(1u, std::thread::hardware_concurrency()) - 1;
    std::function<void()> worker;

    // all under `mutex`
    const auto enqueue = [&](ImportPaths imports) {
        for (auto& [path_expr, path] : imports) {
            if (!path.empty() && !loaded.contains(path)) {
                if (auto [it, inserted] = prefetched_asts.try_emplace(path); inserted) {
                    queue.push_back(&*it);
                }
            }
            prefetched_import_paths.try_emplace(path_expr, std::move(path));
        }
        // spawn only when work outnumbers idle threads
        while (threads.size() < max_threads && queue.size() > idle) {
            threads.emplace_back(utils::COMPILER_THREAD_STACK, worker);
            ++idle;
        }
        cv.notify_all();
    };

    // under `mutex`, and only while nothing is queued or in flight
    const auto solve_all_unsolved = [&] {
        ImportPaths solved{};
        for (const auto& [importer, path_exprs] : std::exchange(all_unsolved, {})) {
            const FileId importer_id = file(symbol_id(importer));
            for (const ast_expr_t* path_expr : path_exprs) {
                const OptId<SymbolId> path = resolve_import_path(importer_id, path_expr);
                solved.emplace_back(path_expr, path.has_value() ? symbol(path.as_id()) : "");
            }
        }
        enqueue(std::move(solved));
    };

    worker = [&] {
        std::unique_lock lock{mutex};
        while (true) {
            cv.wait(lock, [&] { return !queue.empty() || in_flight == 0; });
            if (queue.empty()) {
                if (all_unsolved.empty()) {
                    return; // nothing queued or in flight, so the whole graph is done
                }
                solve_all_unsolved();
                continue;
            }
            Entry* entry = queue.pop_back_val();
            --idle;
            ++in_flight;
            lock.unlock();

            // key outlives the ast, which may borrow it as its name
            const char* name = entry->getKeyData();
            const char* overlay = try_overlay_src_for(entry->getKey());
            FileAst ast = overlay ? FileAst{name, overlay} : FileAst{name};
            std::vector<const ast_expr_t*> unsolved{};
            auto imports = import_paths_of(ast, entry->getKey(), unsolved);

            lock.lock();
            entry->second.emplace(std::move(ast));
            if (!unsolved.empty()) {
                all_unsolved.emplace(entry->getKey(), std::move(unsolved));
            }
            --in_flight;
            ++idle;
            enqueue(std::move(imports));
        }
    };

    {
        std::unique_lock lock{mutex};
        const std::string_view root_path = symbol(files.at(root_id).path);
        std::vector<const ast_expr_t*> unsolved{};
        enqueue(import_paths_of(this->ast(root_id), root_path, unsolved));
        if (!unsolved.empty()) {
            all_unsolved.emplace(root_path, std::move(unsolved));
        }
    }
    worker();
    for (auto& t : threads) {
        t.join();
    }
}

[[nodiscard]] OptId<DefId> Context::make_new_generic_instantiation(
    DefVisitor& def_visitor, DefId did, GenericArgIdSliceId gen_args_id,
    InlineIdMap<CanonicalGenericArgsId, DefId>& instances, std::optional<Span> request_span) {
    def_visitor.visit_as_transparent(did);

    const OptId<DefId> maybe_instance_did
        = FileAstVisitor{*this, def(did).span.file_id}.lower_generic_stmt(
            containing_scope(did), def_ast_node(did), def(did).parent);

    if (maybe_instance_did.empty()) {
        return {};
    }

    // match up compt status
    def(maybe_instance_did.as_id()).compt = def(did).compt;

    // record the instance's generic args
    register_gen_args_for_def(maybe_instance_did.as_id(), gen_args_id);
    instance_to_generic_def.insert(maybe_instance_did.as_id(), did);
    const std::optional<Span> span
        = request_span.has_value() ? request_span : request_span_from_gen_args(did, gen_args_id);
    instance_requests.push_back(InstanceRequest{
        .span = span,
        .requester = active_instances.empty() ? OptId<DefId>{} : active_instances.back(),
        .origin = request_origin(span ? span->file_id : def(did).span.file_id)});
    instance_to_request.insert(maybe_instance_did.as_id(),
                               CountId{static_cast<HirId>(instance_requests.size())});
    // set up for resolving the instantiated def
    def(maybe_instance_did.as_id()).generic = false; // "concretifies" the instatiation
    // make sure generic args are locable
    ScopeId instance_scope = scope_for_def(maybe_instance_did.as_id());
    insert_gen_args_into_scope(did, maybe_instance_did.as_id(), instance_scope, gen_args_id);

    // registered before resolving, so that the instance can name itself
    instances.insert(canonical_gen_args(gen_args_id), maybe_instance_did.as_id());

    const auto og_resol = resol_state_of(did);

    set_resol_state_of(did, Def::resol_state::attempting_insantiation);

    // this resolves the def
    def_visitor.visit_as_dependent(maybe_instance_did.as_id());

    set_resol_state_of(did, og_resol);

    if (maybe_instance_did.empty()) {
        return {};
    }

    return maybe_instance_did;
}

DefId Context::index_def(DefId did) {
    if (register_spans) {
        def_spans.record(def(did).span, did, solve);
    }
    return did;
}

DefId Context::register_top_level_def(SymbolId name, bool pub, bool compt, bool statik,
                                      bool generic, Span span, const ast_stmt_t* stmt,
                                      OptId<DefId> parent) {
    DefId def = index_def(defs.emplace_and_get_id(DefUnevaluated{}, name, pub, compt, statik,
                                                  generic, span, parent, /*is top level*/ true));
    def_resol_states.bump(Def::resol_state::top_level_visited);
    def_ast_nodes.bump(stmt);
    def_mention_states.bump(Def::mention_state::unused);
    return def;
}

DefId Context::register_top_level_def(SymbolId name, bool pub, bool compt, bool statik,
                                      bool generic, Span span, const ast_stmt_t* stmt,
                                      OptId<DefId> parent, uint8_t align_pref, abi_lang abi) {
    DefId def = index_def(
        defs.emplace_and_get_id(Def{DefUnevaluated{}, name, pub, compt, statik, generic, span,
                                    parent, align_pref, /*top_level=*/true, abi}));
    def_resol_states.bump(Def::resol_state::top_level_visited);
    def_ast_nodes.bump(stmt);
    def_mention_states.bump(Def::mention_state::unused);
    return def;
}

DefId Context::register_def(SymbolId name, bool compt, bool statik, uint8_t align_pref, Span span,
                            const ast_stmt_t* stmt, DefValue value, OptId<DefId> parent) {
    DefId def = index_def(defs.emplace_and_get_id(value, name, /*pub*/ false, compt, statik,
                                                  /*generic*/ false, span, parent, align_pref,
                                                  Def::UNORDERED, abi_lang::bear));
    def_resol_states.bump(Def::resol_state::resolved);
    def_ast_nodes.bump(stmt);
    def_mention_states.bump(Def::mention_state::unused);
    return def;
}

DefId Context::register_compt_def(SymbolId name, Span span, OptId<DefId> parent, DefValue value,
                                  const ast_stmt_t* stmt) {
    DefId def = index_def(
        defs.emplace_and_get_id(value, name, true, true, true, /*generic*/ false, span, parent));
    def_resol_states.bump(Def::resol_state::resolved);
    def_ast_nodes.bump(stmt);
    def_mention_states.bump(Def::mention_state::used); // since this is generated
    return def;
}

DefId Context::register_def(SymbolId name, Span span, OptId<DefId> parent, DefValue value,
                            const ast_stmt_t* stmt) {
    DefId def
        = index_def(defs.emplace_and_get_id(value, name, true, false, false, false, span, parent));
    def_resol_states.bump(Def::resol_state::resolved);
    def_ast_nodes.bump(stmt);
    def_mention_states.bump(Def::mention_state::unused);
    return def;
}

void Context::insert_variable(ScopeId scope_id, SymbolId sid, DefId did) {
    scopes.at(scope_id).insert_variable(sid, did);
}

void Context::insert_type(ScopeId scope_id, SymbolId sid, DefId did) {
    scopes.at(scope_id).insert_type(sid, did);
}

[[nodiscard]] IdHashMap<DefId, ScopeId>& Context::defs_to_scopes() { return def_to_scope; }

[[nodiscard]] DefId Context::begin_def_id() const { return defs.begin_id(); }
[[nodiscard]] DefId Context::end_def_id() const { return defs.end_id(); }

[[nodiscard]] Offset Context::offset(IdIdx<Offset> offset_idx) const {
    return offsets.at(offset_idx);
}

ExecId Context::emplace_exec(const ExecValue& value, Span span, bool should_be_compt) {
    const ExecId eid = execs.emplace_and_get_id(*this, value, span, should_be_compt);
    if (register_spans) {
        exec_spans.record(span, eid, solve);
    }
    return eid;
}

ExecId Context::emplace_compt_exec(const ExecValue& value, Span span) {
    return emplace_exec(value, span, true);
}

ExecId Context::reserve_exec(Span span) { return emplace_exec(ExecYield{}, span); }

void Context::set_reserved_exec_value(ExecId eid, const ExecValue& value) {
    [[maybe_unused]] const Exec& exec = execs.at(eid);
    assert(!exec.compt && "reserved execs must never be compt");
    assert(exec.holds<ExecYield>() && !exec.as<ExecYield>().yield_value.has_value()
           && "set_reserved_exec_value called on an exec that was not reserved or already set");
    replace_exec_value(eid, value);
}

void Context::replace_exec_value(ExecId eid, const ExecValue& value) {
    execs.at(eid).value = value;
    if (eid.raw() < exec_to_type_id.size()) {
        exec_to_type_id[eid.raw()] = {};
    }
}

GenericArgId Context::emplace_generic_arg(GenericArgValue value) {
    return generic_args.emplace_and_get_id(value);
}

GenericArgIdSliceId Context::emplace_generic_arg_id_slice(IdSlice<GenericArgId> value) {
    return generic_arg_id_slices.emplace_and_get_id(value);
}

GenericParamId Context::emplace_generic_param(Span span, GenericParamValue value, SymbolId name) {
    return generic_params.emplace_and_get_id(value, name, span);
}

[[nodiscard]] OptId<GenericArgIdSliceId>
Context::try_with_default_gen_args(DefVisitor& def_visitor, DefId did, IdSlice<GenericArgId> args,
                                   Span span) {
    if (!def(did).generic) {
        return {};
    }
    def_visitor.visit_as_dependent(did);
    const auto maybe_params = try_generic_params_for_def(did);
    if (!maybe_params.has_value() || args.len() >= maybe_params->len()) {
        return {};
    }
    const IdSlice<GenericParamId> params = maybe_params.value();
    llvm::SmallVector<GenericArgId> all{};
    for (auto idx = args.begin(); idx != args.end(); ++idx) {
        all.push_back(gen_arg_id(idx));
    }
    for (HirSize i = args.len(); i < params.len(); ++i) {
        const auto maybe_default = gen_param_default(gen_param_id(params.get(i)));
        if (maybe_default.empty()) {
            return {};
        }
        // respanned to the use
        Ovld vs{
            [this, span](TypeId tid) {
                const Type& ty = type(tid);
                return emplace_generic_arg(emplace_type(ty.value, span, ty.mut));
            },
            [this, span](ExecId eid) {
                return emplace_generic_arg(emplace_compt_exec(exec(eid).value, span));
            },
        };
        all.push_back(gen_arg(maybe_default.as_id()).visit(vs));
    }
    return emplace_generic_arg_id_slice(freeze_id_vec(all));
}

[[nodiscard]] std::optional<OptId<DefId>>
Context::try_all_defaults_instance(DefVisitor& def_visitor, DefId did, Span span) {
    const auto maybe_args = try_with_default_gen_args(def_visitor, did, {}, span);
    if (maybe_args.empty()) {
        return std::nullopt;
    }
    const auto maybe_inst = try_generic_instantiation(def_visitor, did, maybe_args.as_id(), span);
    if (maybe_inst.empty()) {
        return OptId<DefId>{};
    }
    return OptId<DefId>{def_visitor.visit_as_dependent(maybe_inst.as_id())};
}

[[nodiscard]] HirSize Context::num_required_gen_params(IdSlice<GenericParamId> params) const {
    HirSize n = 0;
    while (n < params.len() && gen_param_default(gen_param_id(params.get(n))).empty()) {
        ++n;
    }
    return n;
}

FileAst& Context::ast(FileId file_id) { return file_asts.at(files.at(file_id).ast_id); }

const FileAst& Context::ast(FileId file_id) const { return file_asts.at(files.at(file_id).ast_id); }

ScopeId Context::get_or_make_root_scope() {
    if (scopes.empty()) {
        return make_scope(std::nullopt, Span::generated());
    }
    // the top-level scope will have to be the first scope!
    return ScopeId{1};
}

ScopeId Context::root_scope() const {
    // the top-level scope will have to be the first scope!
    assert(this->scopes.size() != 0 && "tried to get the root scope before its creation");
    return ScopeId{1};
}

ScopeId Context::make_scope(OptId<ScopeId> parent_scope, Span span) {
    const auto scope = scopes.emplace_and_get_id(parent_scope, scope_arena);
    if (register_spans) {
        register_span_to_scope(span, scope);
    }
    return scope;
}

ScopeId Context::make_small_scope(OptId<ScopeId> parent_scope, Span span) {
    static constexpr size_t CAP = 0x8;
    return make_scope(parent_scope, CAP, span);
}

ScopeId Context::make_medium_scope(OptId<ScopeId> parent_scope, Span span) {
    static constexpr size_t CAP = 0x10;
    return make_scope(parent_scope, CAP, span);
}

ScopeId Context::make_scope(OptId<ScopeId> parent_scope, HirSize capacity, Span span) {
    const auto scope = scopes.emplace_and_get_id(parent_scope, capacity, scope_arena);
    if (register_spans) {
        register_span_to_scope(span, scope);
    }
    return scope;
}

ScopeId Context::make_compt_scope(ScopeId parent_scope, HirSize capacity) {
    return scopes.emplace_and_get_id(parent_scope, capacity, *temp_scope_arena,
                                     Scope::storage::variables);
}

void Context::register_span_to_scope(Span span, ScopeId scope) {
    if (!span.is_generated()) {
        file_to_spans_to_scopes.at(span.file_id).emplace_back(span, scope);
        spans_to_scopes_sorted = false;
    }
}

ScopeId Context::scope_for_span(Span span) {
    // spans are registered in lowering order, which isn't source order (e.g. every function's scope
    // is registered before any function body's block scope), so sort before the first query
    if (!spans_to_scopes_sorted) {
        for (FileId fid = files.begin_id(); fid != files.end_id(); ++fid) {
            std::ranges::sort(file_to_spans_to_scopes.at(fid), span_order, &SpanScopePair::span);
        }
        spans_to_scopes_sorted = true;
    }
    const std::vector<SpanScopePair>& pairs = file_to_spans_to_scopes.at(span.file_id);
    const auto it = innermost_containing(pairs, span, &SpanScopePair::span);
    // not contained by any registered span (e.g. top-level code, since the root scope has no span)
    return it == pairs.end() ? root_scope() : it->scope;
}

DefId Context::register_generated_deftype(ScopeId scope, SymbolId name, TypeId type_id,
                                          DefId parent, Span span) {
    auto did = index_def(defs.emplace_and_get_id(DefDeftype{.type = type_id}, name, false, false,
                                                 false, false, span, parent));
    this->scope(scope).insert_type(name, did);
    def_resol_states.bump(Def::resol_state::resolved);
    def_ast_nodes.bump();
    def_mention_states.bump(Def::mention_state::used); // used since the compiler is generating this
    return did;
}

bool Context::relinquish_compt_scopes() {

    const size_t chunk_size = temp_scope_arena->first_chunk_size();
    const size_t chunk_cap = temp_scope_arena->chunk_cap();

    // try to catch the arena before it has to alloc a second chunk, but don't do it too undersized.
    // estimate the value with 1/2 + 1/4 + 1/8 + 1/16 = 15/16
    if (chunk_size > ((chunk_cap >> 1) + (chunk_cap >> 2) + (chunk_cap >> 3) + (chunk_cap >> 4))) {
        temp_scope_arena
            = std::make_unique<DataArena>(chunk_cap); // frees old arena and gives us another
        return true;
    }
    return false;
}

Scope& Context::scope(ScopeId scope) { return scopes.at(scope); }

void Context::handle_bump_diag_counts(diag_code code, diag_type type) {
    if (type == diag_type::error) {
        switch (code) {
        case diag_code::imported_file_dne:
            fatal_error_cnt++;
            break;
        default:
            normal_error_cnt++;
            break;
        }
    } else if (type == diag_type::note) {
        note_cnt++;
    } else if (type == diag_type::warning) {
        warning_cnt++;
    } else if (type == diag_type::help) {
        help_cnt++;
    }
}

DiagnosticId Context::emplace_diagnostic(Span span, diag_code code, diag_type type,
                                         OptId<DiagnosticId> next) {
    DiagnosticId id = diagnostics.emplace_and_get_id(span, code, type, next);
    diagnostics_used.bump();
    if (!span.is_generated()) {
        file_to_diagnostics.at(span.file_id).emplace_back(id);
    }
    handle_bump_diag_counts(code, type);
    return id;
}

DiagnosticId Context::emplace_diagnostic(Span span, diag_code code, diag_type type,
                                         DiagnosticInfoValue value, OptId<DiagnosticId> next) {
    DiagnosticId id = diagnostics.emplace_and_get_id(span, code, type, value, next);
    diagnostics_used.bump();
    if (!span.is_generated()) {
        file_to_diagnostics.at(span.file_id).emplace_back(id);
    }
    handle_bump_diag_counts(code, type);
    return id;
}

DiagnosticId Context::emplace_diagnostic(Span span, diag_code code, diag_type type,
                                         DiagnosticMessageValue message_value,
                                         DiagnosticInfoValue value, OptId<DiagnosticId> next) {
    DiagnosticId id = diagnostics.emplace_and_get_id(span, code, type, message_value, value, next);
    diagnostics_used.bump();
    if (!span.is_generated()) {
        file_to_diagnostics.at(span.file_id).emplace_back(id);
    }
    handle_bump_diag_counts(code, type);
    return id;
}

DiagnosticId Context::emplace_diagnostic_with_message_value(Span span, diag_code code,
                                                            diag_type type,
                                                            DiagnosticMessageValue message_value,
                                                            OptId<DiagnosticId> next) {
    DiagnosticId id = diagnostics.emplace_and_get_id(span, code, type, message_value,
                                                     DiagnosticNoOtherInfo{}, next);
    diagnostics_used.bump();
    if (!span.is_generated()) {
        file_to_diagnostics.at(span.file_id).emplace_back(id);
    }
    handle_bump_diag_counts(code, type);
    return id;
}

DiagnosticId Context::emplace_custom_error(Span span, SymbolId msg, DiagnosticInfoValue info) {
    return emplace_diagnostic(span, diag_code::only_message_value_is_meaningful, diag_type::error,
                              DiagnosticMessageValue{DiagnosticCustomComptDiag{.sid = msg}}, info);
}

void Context::print_diagnostics_from(DiagnosticId start) {
    if (has_flag(CLI_FLAG_SILENT)) {
        return;
    }
    for (DiagnosticId d = start; d != diagnostics.end_id(); ++d) {
        print_diagnostic(d);
    }
}

void Context::print_diagnostic(DiagnosticId diag_id, bool print_file, bool force_print) {
    // as to not re-report
    if (diagnostics_used.at(diag_id) && !force_print) {
        return;
    }
    const Diagnostic& diag = diagnostics.at(diag_id);
    // make sure we always start printing at the start of the chain (even if diagnostics are in
    // different files)
    if (diag.prev.has_value() && !diagnostics_used.at(diag.prev.as_id())) {
        print_diagnostic(diag.prev.as_id());
        return;
    }
    // if terse, only print errors and warnings
    if (!terse || diag.type == diag_type::error || diag.type == diag_type::warning) {
        diag.print(*this, this->all_src_locs
                              || print_file); // always print files when --all-src-locs is enabled,
                                              // else this is determined by chaining logic
    }
    // mark used
    diagnostics_used.at(diag_id) = true;
    // try print next
    if (diag.next.has_value() && !diagnostics_used.at(diag.next.as_id())) {
        // only print next's file if it differs
        Span next_span = diagnostics.at(diag.next.as_id()).span;
        bool print_next_file
            = !next_span.is_generated() && (diag.span.file_id != next_span.file_id);
        print_diagnostic(diag.next.as_id(), print_next_file);
    } else if (!compact_diagnostics_enabled()) {
        std::cout << '\n'; // this makes it so there's a new line between the start and end of
                           // none-contiguous diagnostics, which is more readable
    }
}

void Context::link_diagnostic(DiagnosticId diag, DiagnosticId next) {
    diagnostics.at(diag).set_next(next);
    diagnostics.at(next).set_prev(diag);
}

void Context::force_link_diagnostic(DiagnosticId diag) {
    HirId prev_val = diag.raw() - 1;
    if (prev_val == HIR_ID_NONE) {
        return;
    }
    diagnostics.at(DiagnosticId{prev_val}).set_next(diag);
    diagnostics.at(diag).set_prev(DiagnosticId{prev_val});
}

Diagnostic* Context::prev_diagnostic() {
    if (diagnostics.empty()) {
        return {};
    }
    // diagnostics are 1-indexed, so the last one's id is size()
    return &diagnostics.at(DiagnosticId{static_cast<HirId>(diagnostics.size())});
}

bool Context::last_diagnostic_chain_contains(diag_code code) {
    if (diagnostics.empty()) {
        return false;
    }
    DiagnosticId curr
        = DiagnosticId{static_cast<HirSize>(diagnostics.size())}; // since diagnostics are 1-indexed
    while (true) {
        const Diagnostic& d = diagnostics.at(curr);
        if (d.code == code) {
            return true;
        }
        if (d.prev.has_value()) {
            curr = d.prev.as_id();
        } else {
            break;
        }
    }
    return false;
}

Def& Context::def(DefId def_id) { return defs.at(def_id); }

[[nodiscard]] IdSlice<SymbolId> Context::canonical_name(DefId def_id) {
    llvm::SmallVector<SymbolId> names{};
    const Def* curr = &def(def_id);
    // build up [child, child, root]
    while (curr) {
        names.push_back(curr->name);
        curr = curr->parent.has_value() ? &def(curr->parent.as_id()) : nullptr;
    }
    // reverse as to put in proper order for root..child..child
    std::reverse(names.begin(), names.end());
    return freeze_id_vec(names);
}

const Def& Context::try_func_def(DefId def_id) { return def(try_func_did(def_id)); }

DefId Context::try_func_did(DefId def_id) {
    const Def& def = this->def(DefVisitor{*this}.visit_as_transparent(def_id));
    if (def.holds<DefVariable>()) {
        DefVariable var = def.as<DefVariable>();
        if (var.compt_value.has_value()) {
            ExecId compt_val = var.compt_value.as_id();
            const Exec& compt_exec = exec(compt_val);
            if (compt_exec.holds<ExecFnPtr>()) {
                return compt_exec.as<ExecFnPtr>().func_def_id;
            }
        }
    }
    return def_id;
}

FileId Context::file_id(IdIdx<FileId> ididx) const { return file_ids.at(ididx); }

Span Context::function_header_span_for_def(DefId did) const {
    const auto* maybe_node = def_ast_node(did);
    if (!maybe_node) {
        return Span::generated();
    }
    ast_stmt_fn_decl_t* decl;
    if (maybe_node->type == AST_STMT_FN_DECL) {
        decl = maybe_node->stmt.fn_decl;
    } else if (maybe_node->type == AST_STMT_FN_PROTOTYPE) {
        decl = maybe_node->stmt.fn_prototype;
    } else {
        return Span::generated();
    }
    const auto* maybe_rt = decl->return_type;
    if (maybe_rt) {
        return Span{*this, def(did).span.file_id, maybe_node->first, maybe_rt->last};
    }
    return Span{*this, def(did).span.file_id, maybe_node->first,
                decl->only_expr ? decl->expr->first : decl->block_stmt->first};
}

void Context::register_ordered_defs(DefId def, llvm::SmallVectorImpl<DefId>& vec) {
    IdSlice<DefId> def_slice = freeze_id_vec(vec);
    OrderedDefSliceId ord_def_slice_id = ordered_def_slices.emplace_and_get_id(def_slice);
    def_to_ordered_def_slice_id.insert(def, ord_def_slice_id);
}

void Context::register_static_defs(DefId def, llvm::SmallVectorImpl<DefId>& vec) {
    IdSlice<DefId> def_slice = freeze_id_vec(vec);
    OrderedDefSliceId ord_def_slice_id = ordered_def_slices.emplace_and_get_id(def_slice);
    def_to_static_def_slice_id.insert(def, ord_def_slice_id);
}

IdSlice<DefId> Context::ordered_defs_for(DefId def_id) {
    auto maybe_odef_slice_id = def_to_ordered_def_slice_id.at(def_id);
    if (!maybe_odef_slice_id.has_value()) {
        // empty slice
        return IdSlice<DefId>{};
    }
    return ordered_def_slices.at(maybe_odef_slice_id.as_id());
}

[[nodiscard]] IdSlice<DefId> Context::static_defs_for(DefId def_id) {
    auto maybe_odef_slice_id = def_to_static_def_slice_id.at(def_id);
    if (!maybe_odef_slice_id.has_value()) {
        // empty slice
        return IdSlice<DefId>{};
    }
    return ordered_def_slices.at(maybe_odef_slice_id.as_id());
}

Def::resol_state Context::resol_state_of(DefId def) const { return def_resol_states.at(def); }

void Context::set_resol_state_of(DefId def, Def::resol_state resol_state) {
    def_resol_states.at(def) = resol_state;
}

Def::mention_state Context::mention_state_of(DefId def) const { return def_mention_states.at(def); }
void Context::promote_mention_state_of(DefId def, Def::mention_state new_mention_state) {

    // make sure used and mutated is set when appropriate
    if ((new_mention_state == Def::mention_state::mutated
         && mention_state_of(def) == Def::mention_state::used)
        || (new_mention_state == Def::mention_state::used
            && mention_state_of(def) == Def::mention_state::mutated)) {
        def_mention_states.at(def) = Def::mention_state::used_and_mutated;
    }

    // only promote (when current is less than new)
    else if (mention_state_of(def) < new_mention_state) {
        def_mention_states.at(def) = new_mention_state;
    }
}

ScopeId Context::scope_for_def(DefId def_id) const {
    auto hopefully_scope = try_scope_for_def(def_id);
    if (hopefully_scope.has_value()) {
        return hopefully_scope.as_id();
    }
    ERR(def(def_id).span.as_sv(*this));
    assert(false && "tried to get a scope for a top level def that was incompatible");
    return root_scope();
}

[[nodiscard]] const ast_stmt_t* Context::def_ast_node(DefId def_id) const {
    return def_ast_nodes.at(def_id);
}

[[nodiscard]] const ast_expr_t* Context::try_expr_for_func(DefId def_id) const {
    const ast_stmt_t* stmt = def_ast_node(def_id);

    if (stmt && stmt->type == AST_STMT_FN_DECL && stmt->stmt.fn_decl->only_expr) {
        return stmt->stmt.fn_decl->expr;
    }

    const OptId<ExprId> maybe_exid = def_to_exprs.at(def_id);

    if (maybe_exid) {
        return exprs.at(maybe_exid.as_id());
    }

    return nullptr;
}

void Context::insert_expr_for_def(DefId did, const ast_expr_t* expr) {
    const ExprId exid = exprs.emplace_and_get_id(expr);
    def_to_exprs.insert(did, exid);
}

[[nodiscard]] bool Context::is_struct_def(DefId def_id) const {
    const ast_stmt_t* node = def_ast_nodes.at(def_id);
    return node ? node->type == AST_STMT_STRUCT_DEF : def(def_id).holds<DefStruct>();
}

[[nodiscard]] bool Context::is_contract_impl_def(DefId def_id) const {
    return def_ast_nodes.at(def_id)->type == AST_STMT_CONTRACT_IMPL;
}

[[nodiscard]] bool Context::is_variant_def(DefId def_id) const {
    return def_ast_nodes.at(def_id)->type == AST_STMT_VARIANT_DEF;
}

[[nodiscard]] bool Context::is_union_def(DefId def_id) const {
    return def_ast_nodes.at(def_id)->type == AST_STMT_UNION_DEF;
}

OptId<ScopeId> Context::try_scope_for_def(DefId def_id) const {
    const auto& def = defs.at(def_id);
    // no parent means parent scope is root scope
    if (def.holds<DefModule>()) {
        return def.as<DefModule>().scope;
    }
    if (def.holds<DefDeftype>()) {
        const Type& type = this->type(try_decay(def.as<DefDeftype>().type));
        if (type.holds<TypeStruct>()) {
            return def_to_scope.at(type.as<TypeStruct>().def_id);
        }
        if (type.holds<TypeVariant>()) {
            return def_to_scope.at(type.as<TypeVariant>().def_id);
        }
        if (type.holds<TypeUnion>()) {
            return def_to_scope.at(type.as<TypeUnion>().def_id);
        }
        return canon_tid_to_method_scope.at(type.canonical);
    }
    OptId<ScopeId> maybe{};
    if (def.holds<DefFunction>()) {
        maybe = def_to_scope_for_funcs.at(def_id);
    }
    if (maybe.empty()) {
        maybe = def_to_scope.at(def_id);
    }
    return maybe;
}

bool Context::is_top_level_def_with_associated_scope(DefId def_id) const {
    ast_stmt_type_e decl_type = def_ast_nodes.at(def_id)->type;
    return decl_type == AST_STMT_VARIANT_DEF || decl_type == AST_STMT_CONTRACT_DEF
           || decl_type == AST_STMT_STRUCT_DEF || decl_type == AST_STMT_UNION_DEF;
}

FileId Context::def_to_file_id(DefId def) const { return defs.at(def).span.file_id; }

Span Context::make_def_name_span(DefId def, const ast_stmt_t* stmt) const {
    auto fid = def_to_file_id(def);
    auto maybe_name = FileAstVisitor::name_of_ast_decl(stmt);
    if (!maybe_name.has_value()) {
        assert(false && "failed to get name for an AST declaration");
    }
    return Span(fid, ast(fid).buffer(), maybe_name.value());
}

Span Context::make_top_level_def_name_span(DefId def) const {
    return make_def_name_span(def, def_ast_nodes.at(def));
}

const Type& Context::type(IdIdx<TypeId> ididx) const { return type(type_ids.at(ididx)); }
Type& Context::type(IdIdx<TypeId> ididx) { return type(type_ids.at(ididx)); }
const Type& Context::type(TypeId id) const {
    const Type* t = &types.at(id);
    while (t->holds<TypeDeftype>()) {
        t = &types.at(t->as<TypeDeftype>().true_type);
    }
    return *t;
}
Type& Context::type(TypeId id) {
    Type* t = &types.at(id);
    while (t->holds<TypeDeftype>()) {
        t = &types.at(t->as<TypeDeftype>().true_type);
    }
    return *t;
}

TypeId Context::try_decay(TypeId tid) const {
    const Type& type = this->type(tid);
    if (type.holds<TypeRef>()) {
        return type.as<TypeRef>().decayed;
    }
    return tid;
}

TypeId Context::with_mut(TypeId tid, bool mut) {
    const Type mentioned = type_as_mentioned(tid);
    if (type(tid).holds<TypeRef>() || (mentioned.mut == mut && type(tid).mut == mut)) {
        return tid;
    }
    if (mentioned.holds<TypeDeftype>()) {
        const TypeDeftype deftype = mentioned.as<TypeDeftype>();
        const TypeId true_tid = with_mut(deftype.true_type, mut);
        return emplace_type(TypeDeftype{.true_type = true_tid, .definition = deftype.definition},
                            mentioned.span, mut);
    }
    return emplace_type(mentioned.value, mentioned.span, mut);
}

TypeId Context::emplace_ref(TypeId inner, bool mut, Span span) {
    if (const Type& inner_ty = type(inner); inner_ty.holds<TypeRef>()) {
        mut &= ref_is_mut(inner_ty);
        inner = inner_ty.as<TypeRef>().decayed;
    }
    const TypeId decayed = with_mut(inner, false);
    return emplace_type(TypeRef{.inner = mut ? with_mut(inner, true) : decayed, .decayed = decayed},
                        span, false);
}

bool Context::ref_is_mut(const Type& ref_ty) const { return type(ref_ty.as<TypeRef>().inner).mut; }

TypeId Context::with_written_mut(TypeId inferred_tid, TypeId written_tid) {
    const Type written = type(written_tid);
    const Type inferred = type(inferred_tid);
    if (written.holds<TypeRef>() && inferred.holds<TypeRef>()) {
        return emplace_ref(inferred.as<TypeRef>().decayed, ref_is_mut(written), inferred.span);
    }
    return emplace_type(inferred.value, inferred.span, written.mut);
}

DiagnosticId Context::do_todo_diagnostic(Span span, OptId<SymbolId> maybe_sid, diag_type type) {
    if (maybe_sid.empty()) {
        return emplace_diagnostic(span, diag_code::todo_here, type);
    }
    return emplace_diagnostic_with_message_value(
        span, diag_code::todo_here_colon, type,
        DiagnosticSymbolAfterMessage{.sid = maybe_sid.as_id()});
}

/// gets the type value without bypassing deftypes
const Type& Context::type_as_mentioned(IdIdx<TypeId> ididx) const {
    return type_as_mentioned(type_ids.at(ididx));
}
/// gets the type value without bypassing deftypes
Type& Context::type_as_mentioned(IdIdx<TypeId> ididx) {
    return type_as_mentioned(type_ids.at(ididx));
}

[[nodiscard]] const Type& Context::type_as_mentioned(TypeId id) const { return types.at(id); }

/// gets the type value without bypassing deftypes
[[nodiscard]] Type& Context::type_as_mentioned(TypeId id) { return types.at(id); }

TypeId Context::type_id(IdIdx<TypeId> tid) const { return type_ids.at(tid); }

CanonicalTypeId Context::emplace_and_get_canonical_type_id(TypeId first_structural_type_id) {
    return canonical_to_type_id.emplace_and_get_id(first_structural_type_id);
}

CanonicalGenericArgsId Context::emplace_and_get_canonical_gen_args_slice_id(
    GenericArgIdSliceId first_structural_slice_id) {
    return canonical_generic_args_to_first_instance.emplace_and_get_id(first_structural_slice_id);
}

GenericArgIdSliceId Context::get_arg_id_for_canonical_arg_id(CanonicalGenericArgsId canon_id) {
    return canonical_generic_args_to_first_instance.at(canon_id);
}

TypeId Context::emplace_type(const TypeValue& value, Span span, bool mut) {
    TypeId tid
        = types.emplace_and_get_id(value, span, mut && !std::holds_alternative<TypeRef>(value));
    // set canonical
    types.at(tid).canonical = canonical_type_table.canonical(tid);
    if (register_spans) {
        type_spans.record(span, tid, solve);
    }
    return tid;
}
[[nodiscard]] const Exec& Context::exec(ExecId id) const { return execs.at(id); }

[[nodiscard]] const Exec& Context::exec(IdIdx<ExecId> id) const {
    return execs.at(exec_ids.at(id));
}

[[nodiscard]] BlockId Context::emplace_block(Block block) {
    return blocks.emplace_and_get_id(block);
}

[[nodiscard]] const Diagnostic& Context::diagnostic(DiagnosticId did) const {
    return this->diagnostics.at(did);
}

[[nodiscard]] const Block& Context::block(BlockId bid) const { return blocks.at(bid); }

[[nodiscard]] GenericArg Context::gen_arg(GenericArgId id) const { return generic_args.at(id); }

[[nodiscard]] GenericArg Context::gen_arg(IdIdx<GenericArgId> id) const {
    return generic_args.at(generic_arg_ids.at(id));
}

[[nodiscard]] GenericArgId Context::gen_arg_id(IdIdx<GenericArgId> id) const {
    return generic_arg_ids.at(id);
}

[[nodiscard]] IdSlice<GenericArgId> Context::gen_arg_id_slice(GenericArgIdSliceId id) const {
    return generic_arg_id_slices.at(id);
}

[[nodiscard]] OptId<DefId> Context::try_def_id_for_type_id(TypeId tid) const {
    const Type& ty = type(tid);
    if (ty.holds<TypeStruct>()) {
        return ty.as<TypeStruct>().def_id;
    }
    if (ty.holds<TypeVariant>()) {
        return ty.as<TypeVariant>().def_id;
    }
    if (ty.holds<TypeUnion>()) {
        return ty.as<TypeUnion>().def_id;
    }
    return {};
}

[[nodiscard]] GenericParam Context::gen_param(GenericParamId id) const {
    return this->generic_params.at(id);
}

[[nodiscard]] GenericParam Context::gen_param(IdIdx<GenericParamId> id) const {
    return this->generic_params.at(this->generic_param_ids.at(id));
}

[[nodiscard]] GenericParamId Context::gen_param_id(IdIdx<GenericParamId> id) const {
    return this->generic_param_ids.at(id);
}

ExecId Context::exec_id(IdIdx<ExecId> id) const { return exec_ids.at(id); }

[[nodiscard]] IdSlice<ExecId> Context::exec_id_slice(ExecIdSliceId id) const {
    return exec_slices.at(id);
}

[[nodiscard]] ExecIdSliceId Context::emplace_exec_id_slice(IdSlice<ExecId> slice) {
    return exec_slices.emplace_and_get_id(slice);
}

[[nodiscard]] Layout Context::layout(LayoutId id) const { return layouts.at(id); }

[[nodiscard]] LayoutId Context::layout_id(IdIdx<LayoutId> id) const { return layout_ids.at(id); }

[[nodiscard]] LayoutId Context::emplace_layout(Layout lay) {
    return layouts.emplace_and_get_id(lay);
}

[[nodiscard]] const Scope& Context::scope(ScopeId sid) const { return scopes.at(sid); }

[[nodiscard]] const MoveMap& Context::move_map(MoveMapId mid) const { return move_maps.at(mid); }

[[nodiscard]] MoveMap& Context::move_map(MoveMapId mid) { return move_maps.at(mid); }

[[nodiscard]] MoveMapId Context::make_move_map(OptId<MoveMapId> parent, DataArena& arena) {
    return move_maps.emplace_and_get_id(arena, parent);
}

[[nodiscard]] MoveMapId Context::make_persistent_move_map(OptId<MoveMapId> parent) {
    return make_move_map(parent, move_maps_arena);
}

[[nodiscard]] MoveResult Context::moved(MoveMapId mid, DefId did) const {
    return move_map(mid).move_for(*this, did);
}

[[nodiscard]] MoveResult Context::already_moved(MoveMapId mid, DefId did) const {
    return move_map(mid).previous_move_for(*this, did);
}

[[nodiscard]] OptId<DefId> Context::ensure_struct_def(DefId did) const {
    const Def& d = def(did);
    if (d.holds<DefStruct>()) {
        return did;
    }
    if (d.holds<DefDeftype>()) {
        const Type& t = type(d.as<DefDeftype>().type);
        if (t.holds<TypeStruct>()) {
            return t.as<TypeStruct>().def_id;
        }
    }
    return {};
}

[[nodiscard]] OptId<DefId> Context::ensure_struct_or_generic_struct_def(DefId did) const {
    const Def& d = def(did);
    if (d.holds<DefStruct>()) {
        return did;
    }
    if (d.holds<DefGenericStruct>()) {
        return did;
    }
    if (d.holds<DefDeftype>()) {
        const Type& t = type(d.as<DefDeftype>().type);
        if (t.holds<TypeStruct>()) {
            return t.as<TypeStruct>().def_id;
        }
    }
    return {};
}

[[nodiscard]] OptId<DefId> Context::ensure_union_def(DefId did) const {
    const Def& d = def(did);
    if (d.holds<DefUnion>()) {
        return did;
    }
    if (d.holds<DefDeftype>()) {
        const Type& t = type(d.as<DefDeftype>().type);
        if (t.holds<TypeUnion>()) {
            return t.as<TypeUnion>().def_id;
        }
    }
    return {};
}

[[nodiscard]] OptId<DefId> Context::ensure_variant_def(DefId did) const {
    const Def& d = def(did);
    if (d.holds<DefVariant>()) {
        return did;
    }
    if (d.holds<DefDeftype>()) {
        const Type& t = type(d.as<DefDeftype>().type);
        if (t.holds<TypeVariant>()) {
            return t.as<TypeVariant>().def_id;
        }
    }
    return {};
}

[[nodiscard]] DefId Context::def_id(IdIdx<DefId> id) const { return def_ids.at(id); }

OptId<DefId> Context::look_up_variable(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_variable(*this, scope, sid);
}
OptId<DefId> Context::look_up_type(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_type(*this, scope, sid);
}
OptId<DefId> Context::look_up_namespace(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_namespace(*this, scope, sid);
}

OptId<DefId> Context::look_up_local_variable(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_local_variable(*this, scope, sid);
}
OptId<DefId> Context::look_up_local_type(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_local_type(*this, scope, sid);
}
OptId<DefId> Context::look_up_local_namespace(ScopeId scope, SymbolId sid) const {
    return Scope::look_up_local_namespace(*this, scope, sid);
}

OptId<DefId> Context::look_up_scoped(auto on_first, auto on_last, ScopeId scope,
                                     IdSlice<SymbolId> id_slice, Span id_span,
                                     DefVisitor* def_visitor) {
    const auto maybe_start_scope = scoped_look_up_start(scope, id_slice);
    if (maybe_start_scope.empty()) {
        return {};
    }
    ScopeId curr_scope = maybe_start_scope.as_id();
    for (IdIdx<SymbolId> sidx = id_slice.begin(); sidx != id_slice.end(); sidx++) {
        SymbolId sid = symbol_ids.at(sidx);
        // base case, last elem should be the variable
        if (sidx == id_slice.last_elem()) {
            OptId<DefId> maybe
                = (sidx == id_slice.begin()) ? on_first(curr_scope, sid) : on_last(curr_scope, sid);
            return maybe.has_value() ? guard_hid(on_first, scope, maybe.as_id(), id_slice, id_span)
                                     : maybe;
        }
        if (auto maybe_mod = (sidx == id_slice.begin()) ? look_up_namespace(curr_scope, sid)
                                                        : look_up_local_namespace(curr_scope, sid);
            maybe_mod.has_value()) {
            curr_scope = def(guard_hid_namespace(
                                 scope, maybe_mod.as_id(),
                                 IdSlice<SymbolId>{id_slice.begin(),
                                                   sidx.raw() + 1 - id_slice.begin().raw()},
                                 id_span))
                             .as<DefModule>()
                             .scope;
        } else if (auto maybe_type = (sidx == id_slice.begin())
                                         ? look_up_type(curr_scope, sid)
                                         : look_up_local_type(curr_scope, sid);
                   maybe_type.has_value()) {
            promote_mention_state_of(maybe_type.as_id(), Def::mention_state::used);
            DefId type_did = guard_hid_type(
                scope, maybe_type.as_id(),
                IdSlice<SymbolId>{id_slice.begin(), sidx.raw() + 1 - id_slice.begin().raw()},
                id_span);
            if (const auto maybe_args
                = def_visitor ? try_with_default_gen_args(*def_visitor, type_did, {}, id_span)
                              : OptId<GenericArgIdSliceId>{}) {
                const auto maybe_inst = try_generic_instantiation(*def_visitor, type_did,
                                                                  maybe_args.as_id(), id_span);
                if (maybe_inst.empty()) {
                    return {};
                }
                type_did = maybe_inst.as_id();
            }
            const auto maybe_scope = try_scope_for_def(type_did);
            if (maybe_scope.empty()) {
                return {};
            }
            curr_scope = maybe_scope.as_id();
        } else {
            return {}; // none of those
        }
    }
    // never entered the loop, so not found
    return OptId<DefId>{};
}

OptId<DefId> Context::look_up_scoped_variable(ScopeId scope, IdSlice<SymbolId> id_slice,
                                              Span id_span, DefVisitor* def_visitor) {
    return look_up_scoped(
        [this](ScopeId scope, SymbolId sid) { return look_up_variable(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_variable(scope, sid); }, scope,
        id_slice, id_span, def_visitor);
}

OptId<DefId> Context::look_up_scoped_type(ScopeId scope, IdSlice<SymbolId> id_slice, Span id_span,
                                          DefVisitor* def_visitor) {
    return look_up_scoped(
        [this](ScopeId scope, SymbolId sid) { return look_up_type(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_type(scope, sid); }, scope,
        id_slice, id_span, def_visitor);
}
OptId<DefId> Context::look_up_scoped_namespace(ScopeId scope, IdSlice<SymbolId> id_slice,
                                               Span id_span) {
    return look_up_scoped(
        [this](ScopeId scope, SymbolId sid) { return look_up_namespace(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_namespace(scope, sid); }, scope,
        id_slice, id_span);
}
DefId Context::guard_hid_type(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice, Span id_span) {
    return guard_hid([this](ScopeId scope, SymbolId sid) { return look_up_type(scope, sid); },
                     scope, did, id_slice, id_span);
}

DefId Context::guard_hid_variable(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice,
                                  Span id_span) {
    return guard_hid([this](ScopeId scope, SymbolId sid) { return look_up_variable(scope, sid); },
                     scope, did, id_slice, id_span);
}

DefId Context::guard_hid_namespace(ScopeId scope, DefId did, IdSlice<SymbolId> id_slice,
                                   Span id_span) {
    return guard_hid([this](ScopeId scope, SymbolId sid) { return look_up_namespace(scope, sid); },
                     scope, did, id_slice, id_span);
}

OptId<DefId> Context::look_up_scoped_bypassing_visibility(auto on_first, auto on_last,
                                                          ScopeId scope,
                                                          IdSlice<SymbolId> id_slice) {
    const auto maybe_start_scope = scoped_look_up_start(scope, id_slice);
    if (maybe_start_scope.empty()) {
        return {};
    }
    ScopeId curr_scope = maybe_start_scope.as_id();
    for (IdIdx<SymbolId> sidx = id_slice.begin(); sidx != id_slice.end(); sidx++) {
        SymbolId sid = symbol_ids.at(sidx);
        // base case, last elem should be the variable
        if (sidx == id_slice.last_elem()) {
            OptId<DefId> maybe
                = (sidx == id_slice.begin()) ? on_first(curr_scope, sid) : on_last(curr_scope, sid);
            return maybe;
        }
        if (auto maybe_mod = (sidx == id_slice.begin()) ? look_up_namespace(curr_scope, sid)
                                                        : look_up_local_namespace(curr_scope, sid);
            maybe_mod.has_value()) {
            curr_scope = def(maybe_mod.as_id()).as<DefModule>().scope;
        } else if (auto maybe_type = (sidx == id_slice.begin())
                                         ? look_up_type(curr_scope, sid)
                                         : look_up_local_type(curr_scope, sid);
                   maybe_type.has_value()) {
            const OptId<ScopeId> maybe_type_scope = try_scope_for_def(maybe_type.as_id());
            if (maybe_type_scope.empty()) {
                return {};
            }
            curr_scope = maybe_type_scope.as_id();
        } else {
            return {}; // not found
        }
    }
    // not found fallback
    return OptId<DefId>{};
}
OptId<DefId> Context::look_up_scoped_variable_bypassing_visibility(ScopeId scope,
                                                                   IdSlice<SymbolId> id_slice) {
    return look_up_scoped_bypassing_visibility(
        [this](ScopeId scope, SymbolId sid) { return look_up_variable(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_variable(scope, sid); }, scope,
        id_slice);
}

OptId<DefId> Context::look_up_scoped_type_bypassing_visibility(ScopeId scope,
                                                               IdSlice<SymbolId> id_slice) {
    return look_up_scoped_bypassing_visibility(
        [this](ScopeId scope, SymbolId sid) { return look_up_type(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_type(scope, sid); }, scope,
        id_slice);
}
OptId<DefId> Context::look_up_scoped_namespace_bypassing_visibility(ScopeId scope,
                                                                    IdSlice<SymbolId> id_slice) {
    return look_up_scoped_bypassing_visibility(
        [this](ScopeId scope, SymbolId sid) { return look_up_namespace(scope, sid); },
        [this](ScopeId scope, SymbolId sid) { return look_up_local_namespace(scope, sid); }, scope,
        id_slice);
}

[[nodiscard]] std::optional<HirSize> Context::try_member_index(DefId struct_did, ExecId ord_eid) {
    const auto& exec = this->exec(ord_eid);
    if (!exec.holds<ExecConst>() || !exec.as<ExecConst>().holds<u32>()) {
        emplace_diagnostic(exec.span, diag_code::struct_indexing_requires_a_constant_u32_value,
                           diag_type::error);
        return {};
    }
    return guard_member_index(struct_did, exec.as<ExecConst>().as<u32>(), exec.span);
}

[[nodiscard]] std::optional<HirSize> Context::guard_member_index(DefId struct_did, uint64_t idx,
                                                                 Span span) {
    const Def& d = def(struct_did);
    assert(d.holds<DefStruct>());
    const auto ords = d.as<DefStruct>().ordered_members;
    if (idx >= ords.len()) {
        auto d0 = emplace_diagnostic_with_message_value(
            span, diag_code::requested_struct_member, diag_type::error,
            DiagnosticIdxOutOfBounds{
                .idx_sid = symbol_id(std::to_string(idx)),
                .length_sid = symbol_id(std::to_string(ords.len())),
            });
        if (!def(struct_did).as<DefStruct>().anonymous) {
            auto d1 = emplace_diagnostic_with_message_value(
                def(struct_did).span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def(struct_did).name});
            link_diagnostic(d0, d1);
        }
        return {};
    }
    return static_cast<HirSize>(idx);
}

OptId<DefId>
Context::look_up_member_var_guarding_hid(DefId struct_did, SymbolId symbol_id, Span id_span,
                                         ScopeId local_scope,
                                         std::optional<std::reference_wrapper<DiagLinker>> dl) {
    const Def& struct_def = def(struct_did);
    assert(struct_def.holds<DefStruct>());

    DiagLinker loc_dl{*this};

    if (!dl) {
        dl.emplace(std::ref(loc_dl));
    }

    auto maybe_def
        = Scope::look_up_local_variable(*this, struct_def.as<DefStruct>().scope, symbol_id);
    if (maybe_def.empty()) {
        dl->get().link(report_use_of_undeclared(struct_def.as<DefStruct>().scope,
                                                scope_kind::variable, symbol_id, id_span,
                                                {.sub_code = diag_code::not_a_member_variable,
                                                 .local_scope = struct_def.as<DefStruct>().scope}));
        dl->get().link(emplace_diagnostic_with_message_value(
            name_span_for_def(struct_did), diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = struct_def.name}));
        return {};
    }
    const Def& def = this->def(maybe_def.as_id());
    if (!def.holds<DefVariable>()) {
        dl->get().link(emplace_diagnostic_with_message_value(
            id_span, diag_code::id_does_not_name_a_member_variable_of, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_def.name}));
        dl->get().link(emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
        return std::nullopt;
    }
    if (!def.is_ordered()) {
        dl->get().link(emplace_diagnostic_with_message_value(
            id_span, diag_code::id_names_a_non_mem_thru_dot_for, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_def.name}));
        dl->get().link(emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def.name}));
        return std::nullopt;
    }
    if (!def.pub && !scope_has_parent(local_scope, struct_def.as<DefStruct>().scope)) {
        dl->get().link(emplace_diagnostic_with_message_value(
            id_span, diag_code::is_declared_hid, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id}));
        dl->get().link(emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id}));
    }
    return maybe_def;
}

[[nodiscard]] static ScopeId member_scope_of(const Def& d) {
    return d.holds<DefStruct>() ? d.as<DefStruct>().scope : d.as<DefVariant>().scope;
}

[[nodiscard]] OptId<DefId> Context::look_up_member_function_guarding_hid(DefVisitor& def_visitor,
                                                                         DefId struct_did,
                                                                         SymbolId symbol_id,
                                                                         Span id_span,
                                                                         ScopeId local_scope) {
    const Def& struct_def = def(struct_did);
    const SymbolId struct_name = struct_def.name;
    const ScopeId struct_scope = member_scope_of(struct_def);
    auto maybe_did = look_up_variable(struct_scope, symbol_id);
    bool looked_up_on_local = false;
    if (maybe_did.empty()) {
        looked_up_on_local = true;
        maybe_did = look_up_variable(local_scope, symbol_id); // try local scope if not found
    }
    if (maybe_did.has_value()) {
        maybe_did = try_func_did(maybe_did.as_id());
    }
    if (maybe_did.empty()) {
        DiagLinker dl{*this};
        dl.link(report_use_of_undeclared(
            struct_scope, scope_kind::variable, symbol_id, id_span,
            {.sub_code = diag_code::not_a_function, .local_scope = struct_scope}));
        dl.link(emplace_diagnostic_with_message_value(
            name_span_for_def(struct_did), diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = struct_name}));
        return std::nullopt;
    }
    const Def& def = this->try_func_def(def_visitor.visit_as_dependent(maybe_did.as_id()));
    if (!def.holds<DefFunction>() && !def.holds<DefGenericFunction>()
        && !(def.holds<DefVariable>()
             && (type(def.as<DefVariable>().type_id).holds<TypeFnPtr>()
                 || try_invoke_method(def_visitor, def.as<DefVariable>().type_id).has_value()))) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::id_does_not_name_a_method_of, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_name});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def.name});
        link_diagnostic(d0, d1);
        return std::nullopt;
    }
    if (!looked_up_on_local && !def.pub && !scope_has_parent(local_scope, struct_scope)) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::is_declared_hid, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        link_diagnostic(d0, d1);
    }
    return maybe_did;
}

[[nodiscard]] OptId<DefId> Context::look_up_generic_member_function_guarding_hid(
    DefVisitor& def_visitor, const Def& struct_def, SymbolId symbol_id, Span id_span,
    ScopeId local_scope, GenericArgIdSliceId gen_args,
    OptId<GenericArgIdSliceId>* maybe_partial_out) {
    const SymbolId struct_name = struct_def.name;
    const Span struct_span = struct_def.span;
    const ScopeId struct_scope = member_scope_of(struct_def);
    auto maybe_did = look_up_variable(struct_scope, symbol_id);
    bool looked_up_on_local = false;
    if (maybe_did.empty()) {
        looked_up_on_local = true;
        maybe_did = look_up_variable(local_scope, symbol_id);
    }
    bool partial = false;
    if (maybe_did.has_value()) {
        const DefId found_did = maybe_did.as_id();
        if (maybe_partial_out
            && def(def_visitor.visit_as_dependent(found_did)).holds<DefGenericFunction>()
            && gen_arg_id_slice(gen_args).len() < try_num_generic_params_for_def(found_did)) {
            *maybe_partial_out = gen_args;
            partial = true;
        } else {
            maybe_did = try_generic_instantiation(def_visitor, found_did, gen_args);
            if (maybe_did.has_value()) {
                maybe_did = try_func_did(maybe_did.as_id());
            }
        }
    }
    if (maybe_did.empty()) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::id_does_not_name_a_method_of, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_name});
        auto d1 = emplace_diagnostic_with_message_value(
            struct_span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = struct_name});
        link_diagnostic(d0, d1);
        return std::nullopt;
    }
    const Def& def = this->try_func_def(maybe_did.as_id());
    if (!partial && !def.holds<DefFunction>()) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::id_does_not_name_a_method_of, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = struct_name});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def.name});
        link_diagnostic(d0, d1);
        return std::nullopt;
    }
    if (!looked_up_on_local && !def.pub && !scope_has_parent(local_scope, struct_scope)) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::is_declared_hid, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        link_diagnostic(d0, d1);
    }
    return maybe_did;
}

OptId<DefId> Context::look_up_member_function_no_diag_except_hid(const Def& struct_def,
                                                                 SymbolId symbol_id, Span id_span,
                                                                 ScopeId local_scope) {
    auto maybe_def
        = Scope::look_up_local_variable(*this, struct_def.as<DefStruct>().scope, symbol_id);
    if (maybe_def.empty()) {
        return std::nullopt;
    }
    const Def& def = this->try_func_def(maybe_def.as_id());
    if (!def.holds<DefFunction>()) {
        return std::nullopt;
    }
    if (!def.pub && !scope_has_parent(local_scope, struct_def.as<DefStruct>().scope)) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::is_declared_hid, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        link_diagnostic(d0, d1);
    }
    return maybe_def;
}

OptId<DefId> Context::look_up_member_var_no_diag_except_hid(const Def& struct_def,
                                                            SymbolId symbol_id, Span id_span,
                                                            ScopeId local_scope) {
    auto maybe_def
        = Scope::look_up_local_variable(*this, struct_def.as<DefStruct>().scope, symbol_id);
    if (maybe_def.empty()) {
        return std::nullopt;
    }
    const Def& def = this->def(maybe_def.as_id());
    if (!def.holds<DefVariable>()) {
        return std::nullopt;
    }
    if (!def.pub && !scope_has_parent(local_scope, struct_def.as<DefStruct>().scope)) {
        auto d0 = emplace_diagnostic_with_message_value(
            id_span, diag_code::is_declared_hid, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        auto d1 = emplace_diagnostic_with_message_value(
            def.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = symbol_id});
        link_diagnostic(d0, d1);
    }
    return maybe_def;
}

bool Context::scope_has_parent(ScopeId local_scope, ScopeId possible_parent) const {
    ScopeId curr_scope = local_scope;
    while (true) {
        if (curr_scope == possible_parent) {
            return true;
        }
        const Scope* curr = &scope(curr_scope);

        if (curr->parent().empty()) {
            break;
        }
        curr_scope = curr->parent().as_id();
    }
    return false;
}

[[nodiscard]] bool Context::defined_bypassing_visibility(ScopeId scope,
                                                         IdSlice<SymbolId> id_slice) {
    auto maybe_type = look_up_scoped_type_bypassing_visibility(scope, id_slice);
    if (maybe_type.has_value()) {
        return true;
    }
    return look_up_scoped_variable_bypassing_visibility(scope, id_slice).has_value();
}

[[nodiscard]] bool Context::defined(ScopeId scope, IdSlice<SymbolId> id_slice, Span id_span,
                                    bool member) {

    if (member) {
        OptId<DefId> curr_did;
        for (HirSize i = 0; i < id_slice.len(); i++) {
            SymbolId sid = symbol_id(id_slice.get(i));
            OptId<DefId> maybe_did;
            if (curr_did.empty()) {
                maybe_did = look_up_variable(scope, sid);
            } else {
                if (!def(curr_did.as_id()).holds<DefStruct>()) {
                    return false;
                }
                maybe_did = look_up_member_function_no_diag_except_hid(def(curr_did.as_id()), sid,
                                                                       id_span, scope);
                if (maybe_did.empty()) {
                    maybe_did = look_up_member_var_no_diag_except_hid(def(curr_did.as_id()), sid,
                                                                      id_span, scope);
                }
            }

            if (maybe_did.has_value() && i == id_slice.len() - 1) {
                return true;
            }

            // handle thing.len specifically, kinda work-aroundy
            if (i == 0 && maybe_did.has_value() && id_slice.len() == 2
                && symbol_id<"len">() == symbol_id(id_slice.get(1))) {
                const auto did = maybe_did.as_id();
                const Def& d = def(did);
                if (d.holds<DefVariable>() && d.as<DefVariable>().compt_value.has_value()) {
                    DefVisitor def_vis{*this};
                    ComptExprSolver solver{*this, def_vis};
                    const OptId<TypeId> maybe_tid
                        = solver.infer_type_from_exec(d.as<DefVariable>().compt_value.as_id());
                    if (maybe_tid.has_value()) {
                        const auto& ty = type(maybe_tid.as_id());
                        // this is a compt list literal
                        if (ty.holds_any_of<TypeArr, TypeSlice>()) {
                            return true;
                        }
                        if (ty.holds<TypeBuiltin>()
                            && ty.as<TypeBuiltin>().type == builtin_type::str) {
                            return true;
                        }
                    }
                }
                return false;
            }

            if (maybe_did.empty()) {
                return false;
            }
            auto did = maybe_did.as_id();
            const Def& def = this->def(did);
            // try get chained structs
            if (def.holds<DefVariable>()) {
                const DefVariable var_def = def.as<DefVariable>();
                const Type& type = this->type(try_decay(def.as<DefVariable>().type_id));
                if (type.holds<TypeStruct>()) {
                    curr_did = type.as<TypeStruct>().def_id;
                } else if (var_def.compt_value.has_value()) {
                    DefVisitor def_vis{*this};
                    ComptExprSolver solver{*this, def_vis};
                    const OptId<TypeId> maybe_tid
                        = solver.infer_type_from_exec(var_def.compt_value.as_id());
                    if (maybe_tid.has_value()
                        && this->type(maybe_tid.as_id()).holds<TypeStruct>()) {
                        curr_did = this->type(maybe_tid.as_id()).as<TypeStruct>().def_id;
                    } else {
                        return false;
                    }
                } else {
                    return false;
                }
            }
        }
        return true;
    }

    // bypass vis the second time around to not warn multiple times
    auto maybe_type = look_up_scoped_type(scope, id_slice, id_span);

    auto err_when_hid = [this, id_slice, id_span](DefId did) {
        const Def& deffy = def(did);
        if (!deffy.pub) {
            auto d0 = emplace_diagnostic_with_message_value(
                id_span, diag_code::is_declared_hid, diag_type::error,
                DiagnosticIdentifierBeforeMessage{.sid_slice = id_slice});
            auto d1 = emplace_diagnostic_with_message_value(
                deffy.span, diag_code::declared_here, diag_type::note,
                DiagnosticIdentifierBeforeMessage{.sid_slice = id_slice});
            link_diagnostic(d0, d1);
        }
    };

    if (maybe_type.has_value()) {
        err_when_hid(maybe_type.as_id());
        return true;
    }
    auto maybe_var = look_up_scoped_variable_bypassing_visibility(scope, id_slice);

    if (maybe_var.has_value()) {
        err_when_hid(maybe_var.as_id());
        return true;
    }
    return false;
}

IdSlice<SymbolId> Context::symbol_slice(token_ptr_slice_t token_slice) {
    llvm::SmallVector<SymbolId> vec{};
    for (size_t i = 0; i < token_slice.len; i++) {
        const token_t* tkn = token_slice.start[i];
        vec.push_back(symbol_id(tkn));
    }
    return freeze_id_vec(vec);
}

ScopeId Context::containing_scope(DefId did) const {
    auto maybe_parent = defs.at(did).parent;
    // ----- base cases (parent w/ scope)---------
    if (!maybe_parent.has_value()) {
        return root_scope();
    }
    DefId parent_id = maybe_parent.as_id();
    const Def& par_def = def(parent_id);
    if (par_def.holds<DefModule>()) {
        return par_def.as<DefModule>().scope;
    }
    if (par_def.holds<DefScopeWrapper>()) {
        return par_def.as<DefScopeWrapper>().scope;
    }
    auto maybe_structure = try_scope_for_def(parent_id);
    if (maybe_structure.has_value()) {
        return maybe_structure.as_id();
    }
    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^
    // recursive up to find parent's parent scope, etc.
    return containing_scope(parent_id);
}

void Context::register_func_to_scope(DefId did, ScopeId scope_id) {
    def_to_scope_for_funcs.insert(did, scope_id);
}

OptId<ScopeId> Context::func_to_scope(DefId did) { return def_to_scope_for_funcs.at(did); }

Span Context::name_span_for_def(DefId did) const {
    const Def& def = this->def(did);
    if (!def_ast_node(did)) {
        return def.span;
    }
    return Span{*this, def.span.file_id,
                FileAstVisitor::name_of_ast_decl(def_ast_node(did)).value()};
}

SymbolId Context::symbol_id(IdIdx<SymbolId> sididx) const { return symbol_ids.at(sididx); }

bool Context::equivalent_type(TypeId tid1, TypeId tid2) const {
    return type(tid1).canonical == type(tid2).canonical;
}

template <equivalence E>
[[nodiscard]] static bool assignable_from_type_to_impl(Context& ctx, TypeId from, TypeId to) {

    const Type& from_ty = ctx.type(from);
    const Type& to_ty = ctx.type(to);

    // references have special rules since they behave a bit differently (they're not really
    // textbook 'by-value' how other types are)
    if (from_ty.holds_same<TypeRef>(to_ty)) {
        return assignable_from_type_to_refs_impl<E>(ctx, from, to);
    }

    if (from_ty.holds_same<TypeArr>(to_ty)) {
        return assignable_from_type_to_arr_impl<E>(ctx, from, to);
    }

    if (to_ty.holds<TypePtr>() && from_ty.holds<TypeBuiltin>()
        && from_ty.as<TypeBuiltin>().type == builtin_type::nullpointer) {
        return true;
    }

    if constexpr (E == equivalence::exact) {
        TypeComparator<DoNotConsiderMut> equivalent_not_considering_mut_for_one_layer{ctx};

        if (!equivalent_not_considering_mut_for_one_layer(from_ty, to_ty)) {
            return false;
        }
    } else {
        TypeInferer<DoNotConsiderMut> equivalent_not_considering_mut_for_one_layer{ctx};

        if (!equivalent_not_considering_mut_for_one_layer(from_ty, to_ty)) {
            return false;
        }
    }

    const auto from_inner = from_ty.try_inner();
    const auto to_inner = to_ty.try_inner();

    // all good, no inner type
    if (from_inner.empty() && to_inner.empty()) {
        return true;
    }

    // one has an inner and the other doesn't -> not strucurally equivalent if exact, but fine
    // if implicit passed the top-level check (to reach here, it already passed) and neither
    // outer is a ref, sice refs should be explicitly annotated
    if (from_inner.has_value() != to_inner.has_value()) {
        if constexpr (E == equivalence::exact) {
            return false;
        } else {
            return !from_ty.holds<TypeRef>() && !to_ty.holds<TypeRef>();
        }
    }

    if ((from_ty.holds<TypePtr>() || from_ty.holds<TypeSlice>()) && ctx.type(from_inner.as_id()).mut
        && !ctx.type(to_inner.as_id()).mut) {
        return assignable_from_type_to_impl<E>(ctx, from_inner.as_id(), to_inner.as_id());
    }

    // make sure the inners are all the same
    return E == equivalence::exact ? ctx.equivalent_type(from_inner.as_id(), to_inner.as_id())
                                   : ctx.type_inferable_as(from_inner.as_id(), to_inner.as_id());
}

[[nodiscard]] bool Context::assignable_from_type_to(TypeId from, TypeId to) {
    return assignable_from_type_to_impl<equivalence::exact>(*this, from, to);
}

[[nodiscard]] bool Context::assignable_and_inferable_from_type_to(TypeId from, TypeId to) {
    return assignable_from_type_to_impl<equivalence::implicit>(*this, from, to);
}

template <equivalence E>
[[nodiscard]] static bool assignable_from_type_to_refs_impl(Context& ctx, TypeId from, TypeId to) {

    const Type& from_ty = ctx.type(from);
    const Type& to_ty = ctx.type(to);

    assert(from_ty.holds_same<TypeRef>(to_ty));

    // cannot assign a const ref to a mut ref
    if (ctx.ref_is_mut(to_ty) && !ctx.ref_is_mut(from_ty)) {
        return false;
    }

    return assignable_from_type_to_impl<E>(ctx, from_ty.as<TypeRef>().decayed,
                                           to_ty.as<TypeRef>().decayed);
}

template <equivalence E>
[[nodiscard]] static bool assignable_from_type_to_arr_impl(Context& ctx, TypeId from, TypeId to) {

    const Type& from_ty = ctx.type(from);
    const Type& to_ty = ctx.type(to);

    assert(from_ty.holds_same<TypeArr>(to_ty));

    if (from_ty.as<TypeArr>().canonical_size != to_ty.as<TypeArr>().canonical_size) {
        return false;
    }

    // arrays outer is somewhat arbitrary, the element-wise assignability is what matter (these
    // are the inner tids) .as_id() is safe here because we know both of these hold arr types
    // which always have inner types
    return assignable_from_type_to_impl<E>(ctx, from_ty.try_inner().as_id(),
                                           to_ty.try_inner().as_id());
}

[[nodiscard]] bool Context::equivalent_type_ignoring_mut(TypeId tid1, TypeId tid2) {
    return TypeTransformer<TypeComparator<DoNotConsiderMut>>{*this}(tid1, tid2);
}

bool Context::type_inferable_as(TypeId tid1, TypeId tid2) {
    return TypeTransformer<TypeInferer<DoConsiderMut>>{*this}(tid1, tid2);
}

bool Context::equivalent_type_slice(IdSlice<TypeId> s1, IdSlice<TypeId> s2) const {
    if (s1.len() != s2.len()) {
        return false;
    }

    for (HirSize i = 0; i < s1.len(); i++) {
        TypeId t1 = type_id(s1.get(i));
        TypeId t2 = type_id(s2.get(i));
        if (!equivalent_type(t1, t2)) {
            return false;
        }
    }

    return true;
}

bool Context::type_castable_to(TypeId from, TypeId to) const {
    if (equivalent_type(from, to)) {
        return true;
    }
    if ((is_str_type(from) && is_byte_slice_type(to, false))
        || (is_byte_slice_type(from, true) && is_str_type(to))) {
        return true;
    }
    // pointers cast to the ints as wide as them
    if (type(from).holds<TypePtr>() && type(to).holds<TypeBuiltin>()) {
        const builtin_type bt = type(to).as<TypeBuiltin>().type;
        return bt == builtin_usize_type() || bt == builtin_isize_type();
    }
    // fn ptrs cast when their params and returns differ only in what they point to
    if (type(from).holds<TypeFnPtr>() && type(to).holds<TypeFnPtr>()) {
        const TypeFnPtr& f = type(from).as<TypeFnPtr>();
        const TypeFnPtr& t = type(to).as<TypeFnPtr>();
        const auto points_alike = [this](TypeId a, TypeId b) {
            return equivalent_type(a, b)
                   || (type(a).holds_any_of<TypePtr, TypeRef>()
                       && type(b).holds_any_of<TypePtr, TypeRef>());
        };
        if (f.param_types.len() != t.param_types.len()
            || f.return_type.has_value() != t.return_type.has_value()
            || (f.return_type && !points_alike(f.return_type.as_id(), t.return_type.as_id()))) {
            return false;
        }
        for (HirSize i = 0; i < f.param_types.len(); ++i) {
            if (!points_alike(type_id(f.param_types.get(i)), type_id(t.param_types.get(i)))) {
                return false;
            }
        }
        return true;
    }
    return type(from).castable_to(type(to));
}

bool Context::is_str_type(TypeId tid) const {
    const Type& ty = type(tid);
    return ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::str;
}

bool Context::is_byte_slice_type(TypeId tid, bool allow_mut) const {
    const Type& ty = type(tid);
    if (!ty.holds<TypeSlice>()) {
        return false;
    }
    const Type& inner = type(ty.as<TypeSlice>().inner);
    return inner.holds<TypeBuiltin>() && inner.as<TypeBuiltin>().type == builtin_type::u8
           && (allow_mut || !inner.mut);
}

bool Context::var_binds_ref(TypeId written_tid, TypeId inferred_tid) const {
    const Type& written = type(written_tid);
    return written.holds<TypeVar>() && !written.mut && type(inferred_tid).holds<TypeRef>();
}

TypeId Context::var_type_for_init(TypeId written_tid, const ast_expr_t* rhs) {
    while (rhs->type == AST_EXPR_GROUPING) {
        rhs = rhs->expr.grouping.expr;
    }
    const Type written = type(written_tid);
    if (!written.holds<TypeVar>() || written.mut || rhs->type != AST_EXPR_BORROW) {
        return written_tid;
    }
    return emplace_ref(written_tid, rhs->expr.borrow.mut != nullptr, written.span);
}

bool Context::guard_non_assignable_inferred_type(TypeId from, TypeId to, Span from_span) {
    if (!assignable_and_inferable_from_type_to(from, to)) {
        const auto d0 = emplace_diagnostic_with_message_value(
            from_span, diag_code::cannot_convert_value_of_type, diag_type::error,
            DiagnosticTypeToType{.from = from, .to = to});
        if (type(from).holds<TypeRef>()
            && assignable_and_inferable_from_type_to(type(from).as<TypeRef>().decayed, to)) {
            const Type to_ty = type(to);
            if (to_ty.holds<TypeVar>()) {
                link_diagnostic(d0, emplace_diagnostic_with_message_value(
                                        to_ty.span, diag_code::replace_with, diag_type::help,
                                        DiagnosticTypeAfterMessage{.tid = type_for_var(false)}));
                return true;
            }
            const auto inner_replacement_tid
                = to_ty.mut ? emplace_type(to_ty.value, Span::generated(), false) : to;
            const TypeId replacement_tid
                = emplace_ref(inner_replacement_tid, ref_is_mut(type(from)), Span::generated());
            const auto d1 = emplace_diagnostic(
                to_ty.span, diag_code::replace_with, diag_type::help,
                DiagnosticCanonicalTypeAfterMessage{.tid = replacement_tid},
                DiagnosticSubCode{.sub_code = diag_code::write_this_as_a_reference_type});
            link_diagnostic(d0, d1);
        }
        return true;
    }
    return false;
}

TypeId Context::without_binding_mut(TypeId param_tid) {
    return type(param_tid).holds<TypeRef>() ? param_tid : with_mut(param_tid, false);
}

OptId<DefId> Context::try_associated_type(TypeId tid) const {
    const Type& mentioned = type_as_mentioned(tid);
    if (!mentioned.holds<TypeDeftype>()) {
        return {};
    }
    const DefId did = mentioned.as<TypeDeftype>().definition;
    const Def& d = def(did);
    if (d.holds<DefDeftype>() && d.as<DefDeftype>().associated) {
        return did;
    }
    return {};
}

bool Context::receiver_satisfies_contract(TypeId ct_tid, TypeId fn_tid, TypeId self_tid) {
    const Type& ct_ty = type(ct_tid);
    const Type& fn_ty = type(fn_tid);
    if (!ct_ty.holds<TypeRef>() || !fn_ty.holds<TypeRef>() || !ref_is_mut(ct_ty)
        || ref_is_mut(fn_ty)) {
        return false;
    }
    return inferable_as_self(without_binding_mut(try_decay(ct_tid)),
                             without_binding_mut(try_decay(fn_tid)), self_tid);
}

bool Context::compatible_contract_params(IdSlice<TypeId> s1, IdSlice<TypeId> s2, TypeId self_tid,
                                         bool takes_self) {
    if (s1.len() != s2.len()) {
        return false;
    }

    if (s1.len() == 0) {
        return true;
    }

    for (HirSize i = 0; i < s1.len(); i++) {
        TypeId t1 = without_binding_mut(type_id(s1.get(i)));
        TypeId t2 = without_binding_mut(type_id(s2.get(i)));
        // the inferable_as use lets structs supply themselves as `Self` for contracts, since
        // contract forward a Self as a deftype to var
        if (!inferable_as_self(t1, t2, self_tid)
            && !(takes_self && i == 0 && receiver_satisfies_contract(t1, t2, self_tid))) {
            return false;
        }
    }

    return true;
}

bool Context::report_invalid_return_type(OptId<TypeId>& maybe_return_tid, bool is_compt) {
    const TypeId return_tid = maybe_return_tid.as_id();
    const Type& ty = type(return_tid);
    DiagLinker dlinker{*this};
    if (TypeTransformer<TypeContainsVar>{*this}(return_tid) && !is_compt) {
        dlinker.link(emplace_diagnostic_with_message_value(
            ty.span, diag_code::invalid_return_type, diag_type::error,
            DiagnosticTypeAfterMessage{.tid = return_tid}));
        dlinker.link(emplace_diagnostic(ty.span, diag_code::return_type_must_be_an_explicit_type,
                                        diag_type::note, DiagnosticInfoNoPreview{}));
        dlinker.link(emplace_diagnostic(
            ty.span, diag_code::replace_occurences_of_var_with_an_explicit_type, diag_type::help));
        return true;
    }
    if (ty.holds<TypeBuiltin>() && ty.as<TypeBuiltin>().type == builtin_type::voidd) {
        maybe_return_tid = {};
    }
    return false;
}

bool Context::holds_variant_by_value(DefVisitor& def_visitor, TypeId tid, OptId<DefId>& via) {
    const Type ty = type(tid);
    if (ty.holds<TypeVariant>()) {
        return true;
    }
    if (ty.holds<TypeDeftype>()) {
        return holds_variant_by_value(def_visitor, ty.as<TypeDeftype>().true_type, via);
    }
    if (ty.holds<TypeArr>()) {
        return holds_variant_by_value(def_visitor, ty.as<TypeArr>().inner, via);
    }
    if (!ty.holds<TypeStruct>() && !ty.holds<TypeUnion>()) {
        return false;
    }
    const DefId did = def_visitor.visit_and_resolve_if_needed(
        ty.holds<TypeStruct>() ? ty.as<TypeStruct>().def_id : ty.as<TypeUnion>().def_id);
    if (resol_state_of(did) != Def::resol_state::resolved || is_poisoned_aggregate(did)) {
        return false;
    }
    for (const auto didx : ordered_defs_for(did)) {
        const Def member = def(didx);
        if (!member.statik && member.holds<DefVariable>()
            && holds_variant_by_value(def_visitor, member.as<DefVariable>().type_id, via)) {
            if (via.empty()) {
                via = def_id(didx);
            }
            return true;
        }
    }
    return false;
}

void Context::report_if_invalid_in_c_abi(DefVisitor& def_visitor, DefId fn_did, TypeId tid) {
    if (def(fn_did).abi != abi_lang::c) {
        return;
    }
    DiagLinker dl{*this};
    if (!type(try_decay(tid)).holds<TypeArr>()) {
        OptId<DefId> via{};
        if (!holds_variant_by_value(def_visitor, tid, via)) {
            return;
        }
        const Span span = type(tid).span;
        dl.link(emplace_diagnostic(span, diag_code::c_abi_functions_cannot_pass_variants_by_value,
                                   diag_type::error));
        if (via.has_value()) {
            const Def& member = def(via.as_id());
            dl.link(emplace_diagnostic_with_message_value(
                member.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = member.name}));
        }
        dl.link(emplace_diagnostic(span, diag_code::pass_a_pointer_instead, diag_type::help,
                                   DiagnosticInfoNoPreview{}));
        return;
    }
    dl.link(emplace_diagnostic(
        type(tid).span, diag_code::c_abi_functions_cannot_pass_arrays_by_value, diag_type::error));
    dl.link(emplace_diagnostic(type(tid).span,
                               diag_code::pass_a_pointer_to_the_first_element_instead,
                               diag_type::help, DiagnosticInfoNoPreview{}));
}

void Context::report_if_compt_needs_drop(DefId did, TypeId tid) {
    if (def(did).compt && !type_is_copyable(tid)) {
        emplace_diagnostic(type(tid).span,
                           diag_code::compt_values_cannot_be_of_a_type_that_needs_destruction,
                           diag_type::error);
        if (const auto maybe_did = try_def_for_type(tid)) {
            const Def& def = this->def(maybe_did.as_id());
            force_link_diagnostic(emplace_diagnostic_with_message_value(
                name_span_for_def(maybe_did.as_id()), diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = def.name}));
        }
    }
}

DiagRange Context::report_invalid_contract(DefId did, IdSlice<SymbolId> contract_sid,
                                           Span contract_mention_span) {
    DiagLinker dl{*this};
    if (def(did).holds<DefGenericContract>()) {
        dl.link(emplace_diagnostic(contract_mention_span, diag_code::invalid_contract,
                                   diag_type::error,
                                   DiagnosticSubCode{diag_code::raw_use_of_generic_contract}));
        dl.link(emplace_diagnostic_with_message_value(
            def(did).span, diag_code::declared_here_as_generic, diag_type::note,
            DiagnosticIdentifierBeforeMessage{.sid_slice = contract_sid}));
    } else {
        dl.link(emplace_diagnostic(contract_mention_span, diag_code::invalid_contract,
                                   diag_type::error, DiagnosticSubCode{diag_code::not_a_contract}));
        dl.link(emplace_diagnostic_with_message_value(
            def(did).span, diag_code::declared_here, diag_type::note,
            DiagnosticIdentifierBeforeMessage{.sid_slice = contract_sid}));
    }
    return dl.range();
}

DiagRange Context::report_deftype_to_mut_type(TypeId tid) {
    DiagLinker dl{*this};
    const Type& ty = type(tid);
    dl.link(emplace_diagnostic(ty.span, diag_code::top_level_mut_in_a_deftypes_type_is_ignored,
                               diag_type::warning));
    dl.link(emplace_diagnostic_with_message_value(
        ty.span, diag_code::replace_with, diag_type::help,
        DiagnosticTypeAfterMessage{.tid = ty.holds<TypeBuiltin>()
                                              ? type_for_builtin(ty.as<TypeBuiltin>().type)
                                              : emplace_type(ty.value, ty.span, false)}));
    return dl.range();
}

static constexpr std::array PREFIX_KINDS{scope_kind::namespacee, scope_kind::type};

static bool can_suggest_at_end_of_path(const Context& context, DefId did, scope_kind kind,
                                       const UndeclaredReportOpts& opts) {
    const Def& def = context.def(did);
    if (opts.local_scope.has_value()) {
        switch (kind) {
        case scope_kind::namespacee:
            return context.look_up_local_namespace(opts.local_scope.as_id(), def.name) == did;
        case scope_kind::variable:
            return context.look_up_local_variable(opts.local_scope.as_id(), def.name) == did;
        case scope_kind::type:
            return context.look_up_local_type(opts.local_scope.as_id(), def.name) == did;
        }
    }
    if (kind == scope_kind::type) {
        return !opts.or_variant_field || context.is_variant_field(did);
    }
    if (kind == scope_kind::namespacee) {
        return true;
    }
    if (opts.search_all_kinds) {
        const ast_stmt_t* node = context.def_ast_node(did);
        return node && (node->type == AST_STMT_FN_DECL || node->type == AST_STMT_FN_PROTOTYPE);
    }
    return def.statik || context.is_function(did) || def.parent.empty()
           || context.def(def.parent.as_id()).holds<DefModule>();
}

DiagRange Context::report_use_of_undeclared(ScopeId scope, scope_kind scope_kind, SymbolId sid,
                                            Span id_span, UndeclaredReportOpts opts) {
    return report_use_of_undeclared(scope, scope_kind, freeze_id_vec(llvm::SmallVector{sid}),
                                    id_span, opts);
}

DiagRange Context::report_use_of_undeclared(ScopeId scope, scope_kind scope_kind,
                                            IdSlice<SymbolId> sid_slice, Span id_span,
                                            UndeclaredReportOpts opts) {
    diag_code code;
    switch (scope_kind) {
    case scope_kind::namespacee:
        code = diag_code::use_of_undeclared_mod;
        break;
    case scope_kind::variable:
        code = diag_code::use_of_undeclared_identifier;
        break;
    case scope_kind::type:
        code = diag_code::use_of_undeclared_type;
        break;
    }
    DiagLinker dl{*this};
    dl.link(emplace_diagnostic(id_span, opts.code.value_or(code), diag_type::error,
                               DiagnosticIdentifierAfterMessage{.sid_slice = sid_slice},
                               DiagnosticSubCode{.sub_code = opts.sub_code}));
    const bool qualified = sid_slice.len() > 1;
    llvm::SmallVector<enum scope_kind, 3> kinds{scope_kind};
    if (opts.search_all_kinds) {
        kinds = {scope_kind::namespacee, scope_kind::type, scope_kind::variable};
    } else if (qualified && opts.or_variant_field) {
        kinds.push_back(scope_kind::type);
    }
    llvm::SmallVector<SymbolId, 8> path;
    for (const auto sidx : sid_slice) {
        path.push_back(symbol_id(sidx));
    }
    const ScopeId start = qualified ? scope : opts.local_scope.get_or(scope);
    const auto walk = walk_path_quietly(start, path, kinds);
    if (!walk || walk->resolved == path.size()) {
        return dl.range();
    }

    const HirSize bad = walk->resolved;
    const auto accept = [&](SymbolId sid) -> bool {
        if (!qualified) {
            return true;
        }
        path[bad] = sid;
        const auto fixed = walk_path_quietly(start, path, kinds);
        return fixed && fixed->resolved == path.size()
               && can_suggest_at_end_of_path(*this, fixed->last_did.as_id(), fixed->last_kind,
                                             opts);
    };
    const bool local_only = qualified ? bad != 0 : opts.local_scope.has_value();
    const auto [match_sid, match_did] = best_match_for_undeclared_symbol(
        *walk, bad + 1 == path.size() ? llvm::ArrayRef(kinds) : PREFIX_KINDS, sid_slice, id_span,
        local_only, accept);
    if (match_sid.has_value()) {
        path[bad] = match_sid.as_id();
        const IdSlice<SymbolId> suggested = freeze_id_vec(path);
        dl.link(emplace_diagnostic_with_message_value(
            id_span, opts.suggestion_code, diag_type::help,
            DiagnosticIdentifierAfterMessage{.sid_slice = suggested}));
        dl.link(emplace_diagnostic_with_message_value(
            name_span_for_def(match_did.as_id()), diag_code::declared_here, diag_type::note,
            DiagnosticIdentifierBeforeMessage{.sid_slice = suggested.sub_slice_n(bad + 1)}));
    }
    return dl.range();
}

std::optional<Context::PathWalk>
Context::walk_path_quietly(ScopeId start, llvm::ArrayRef<SymbolId> path,
                           llvm::ArrayRef<scope_kind> leaf_kinds) const {
    PathWalk walk{.base = start, .base_did = {}, .resolved = 0, .last_did = {}, .last_kind = {}};
    for (const SymbolId sid : path) {
        const bool first = walk.resolved == 0;
        const bool last = walk.resolved + 1 == path.size();
        OptId<DefId> found{};
        for (const auto kind : last ? leaf_kinds : PREFIX_KINDS) {
            found = first ? Scope::look_up(*this, walk.base, sid, kind)
                          : scope(walk.base).look_up_local(sid, kind);
            if (found.has_value()) {
                walk.last_kind = kind;
                break;
            }
        }
        if (found.empty()) {
            return walk;
        }
        DefId did = found.as_id();
        const Def& found_def = def(did);
        if (!found_def.pub
            && Scope::look_up(*this, start, found_def.name, walk.last_kind) != found) {
            return std::nullopt;
        }
        walk.resolved++;
        walk.last_did = did;
        if (last) {
            break;
        }
        if (found_def.holds<DefDeftype>()) {
            did = try_def_for_type(try_decay(found_def.as<DefDeftype>().type)).get_or(did);
        }
        const auto next = try_scope_for_def(did);
        if (next.empty()) {
            return std::nullopt;
        }
        walk.base = next.as_id();
        walk.base_did = did;
    }
    return walk;
}

std::pair<OptId<SymbolId>, OptId<DefId>> Context::best_match_for_undeclared_symbol(
    const PathWalk& walk, llvm::ArrayRef<scope_kind> kinds, IdSlice<SymbolId> sid_slice,
    Span id_span, bool local_only, llvm::function_ref<bool(SymbolId)> accept) {
    const SymbolId sid = symbol_id(sid_slice.get(walk.resolved));
    const Span base_decl
        = walk.base_did.has_value() ? name_span_for_def(walk.base_did.as_id()) : Span::generated();
    const auto same_path = [this, sid_slice](IdSlice<SymbolId> other) -> bool {
        if (other.len() != sid_slice.len()) {
            return false;
        }
        for (HirSize i = 0; i < other.len(); i++) {
            if (symbol_id(other.get(i)) != symbol_id(sid_slice.get(i))) {
                return false;
            }
        }
        return true;
    };
    for (auto curr = symbol_to_leven_search.at(sid); curr.has_value();
         curr = leven_search_cache[curr.as_id().raw() - 1].next) {
        const LevenSearch& cached = leven_search_cache[curr.as_id().raw() - 1];
        if (cached.file_id == id_span.file_id && cached.span_start == id_span.start
            && cached.base_decl == base_decl && same_path(cached.path)) {
            if (cached.match_sid.has_value() && !accept(cached.match_sid.as_id())) {
                return {};
            }
            return {cached.match_sid, cached.match_did};
        }
    }
    if (leven_search_cache.size() >= MAX_LEVEN_SEARCHES) {
        return {};
    }

    std::string_view s = symbol(sid);
    HirSize max_acceptable{};
    switch (s.length()) {
    case 0:
    case 1:
    case 2:
        return {};
    case 3:
    case 4:
        max_acceptable = 1;
        break;
    case 5:
    case 6:
        max_acceptable = 2;
        break;
    case 7:
    case 8:
    case 9:
        max_acceptable = 3;
        break;
    default:
        max_acceptable = s.length() / 3;
        break;
    }

    std::pair<OptId<SymbolId>, OptId<DefId>> maybe_match{};
    HirSize best_dist = max_acceptable + 1;
    const auto consider = [this, sid, accept, &best_dist, &maybe_match](Scope::Entry e) {
        const HirSize dist = levenshtein_distance(sid, e.key(), best_dist - 1);
        if (dist < best_dist && accept(e.key())) {
            best_dist = dist;
            maybe_match = std::pair(e.key(), e.val());
        }
    };
    const auto cannot_improve = [&best_dist] -> bool { return best_dist <= 1; };

    for (const auto kind : kinds) {
        for (OptId<ScopeId> curr = walk.base; curr.has_value() && !cannot_improve();
             curr = local_only ? OptId<ScopeId>{} : scope(curr.as_id()).parent()) {
            const Scope& curr_scope = scope(curr.as_id());
            switch (kind) {
            case scope_kind::namespacee:
                curr_scope.for_each_local_namespace(consider, cannot_improve);
                break;
            case scope_kind::variable:
                curr_scope.for_each_local_variable(consider, cannot_improve);
                break;
            case scope_kind::type:
                curr_scope.for_each_local_type(consider, cannot_improve);
                break;
            }
        }
    }

    leven_search_cache.push_back(LevenSearch{.file_id = id_span.file_id,
                                             .span_start = id_span.start,
                                             .path = sid_slice,
                                             .base_decl = base_decl,
                                             .match_sid = maybe_match.first,
                                             .match_did = maybe_match.second,
                                             .next = symbol_to_leven_search.at(sid)});
    symbol_to_leven_search.insert(
        sid, LevenSearch::id_type{static_cast<HirId>(leven_search_cache.size())});

    return maybe_match;
}

HirSize Context::levenshtein_distance(SymbolId sid1, SymbolId sid2, HirSize max_acceptable) {
    std::string_view s1 = symbol(sid1);
    std::string_view s2 = symbol(sid2);

    if (s1.size() < s2.size()) {
        std::swap(s1, s2);
    }

    const size_t m = s1.size();
    const size_t n = s2.size();

    if (m - n > max_acceptable) {
        return HIR_SIZE_MAX;
    }
    if (n == 0) {
        return m;
    }

    // represents a single row of the dp matrix
    lev_dist_scratch.resize(n + 1);
    std::iota(lev_dist_scratch.begin(), lev_dist_scratch.end(), 0);

    for (size_t i = 1; i <= m; ++i) {
        HirSize prev_diagonal = lev_dist_scratch[0];
        lev_dist_scratch[0] = i;

        for (size_t j = 1; j <= n; ++j) {
            size_t temp = lev_dist_scratch[j];
            if (s1[i - 1] == s2[j - 1]) {
                lev_dist_scratch[j] = prev_diagonal; // chars match; no edit needed
            } else {
                lev_dist_scratch[j] = 1
                                      + std::min({
                                          lev_dist_scratch[j],     // Deletion
                                          lev_dist_scratch[j - 1], // Insertion
                                          prev_diagonal            // Substitution
                                      });
            }
            prev_diagonal = temp;
        }
    }

    const HirSize dist = lev_dist_scratch[n];
    return dist > max_acceptable ? HIR_SIZE_MAX : dist;
}

/// checks if a Def is a struct without resolving it
bool Context::is_struct(DefId did) const {
    const auto* node = def_ast_node(did);
    if (!node) {
        return false;
    }
    return node->type == AST_STMT_STRUCT_DEF;
}
/// checks if a Def is a struct without resolving it
bool Context::is_union(DefId did) const { return def_ast_node(did)->type == AST_STMT_UNION_DEF; }
/// checks if a Def is a struct without resolving it
bool Context::is_variant(DefId did) const {
    const auto* node = def_ast_node(did);
    if (!node) {
        return false;
    }
    return node->type == AST_STMT_VARIANT_DEF;
}

bool Context::is_function(DefId did) const {
    const auto* node = def_ast_node(did);
    if (!node) {
        return false;
    }
    return node->type == AST_STMT_FN_DECL;
}

bool Context::is_variant_field(DefId did) const {
    const auto* node = def_ast_node(did);
    if (!node) {
        return false;
    }
    return node->type == AST_STMT_VARIANT_FIELD_DECL;
}

bool Context::is_contract(DefId did) const {
    const auto* node = def_ast_node(did);
    if (!node) {
        return false;
    }
    return node->type == AST_STMT_CONTRACT_DEF;
}

bool Context::def_id_slice_contains_def_id(IdSlice<DefId> def_id_slice, DefId def_id) const {
    for (auto didx = def_id_slice.begin(); didx != def_id_slice.end(); didx++) {
        if (this->def_id(didx) == def_id) {
            return true;
        }
    }
    return false;
}

IdSlice<SymbolId> Context::try_singly_qualified_name(DefId did) {
    llvm::SmallVector<SymbolId, 2> sids{};

    const Def& def = this->def(did);

    if (def.parent.has_value()) {
        sids.push_back(this->def(def.parent.as_id()).name);
    }

    sids.push_back(def.name);

    return freeze_id_vec(sids);
}

bool Context::check_variant_field_has_parent(DiagLinker& dl, DefId variant_field_did,
                                             DefId variant_did, Span id_span) {
    if (def(variant_field_did).parent.as_id() != variant_did) {
        dl.link(emplace_diagnostic_with_message_value(
            id_span, diag_code::is_not_a_variation_of_variant, diag_type::error,
            DiagnosticSymbolBeforeAndAfterMessage{.before_sid = def(variant_field_did).name,
                                                  .after_sid = def(variant_did).name}));

        dl.link(
            emplace_diagnostic(id_span, diag_code::is_a_field_of_variant, diag_type::note,
                               DiagnosticSymbolBeforeAndAfterMessage{
                                   .before_sid = def(variant_field_did).name,
                                   .after_sid = def(def(variant_field_did).parent.as_id()).name},
                               DiagnosticInfoNoPreview{}));
        dl.link(emplace_diagnostic_with_message_value(
            def(def(variant_field_did).parent.as_id()).span, diag_code::declared_here,
            diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def(def(variant_field_did).parent.as_id()).name}));
        return false;
    }
    return true;
}

bool Context::func_sigs_match_for_contract(DefId did1, DefId did2, TypeId self_tid) {
    const Def& def1 = def(did1);
    const Def& def2 = def(did2);

    IdSlice<TypeId> param_tids1;
    OptId<TypeId> return_tid1;
    IdSlice<TypeId> param_tids2;
    OptId<TypeId> return_tid2;
    bool discardable1{};
    bool discardable2{};
    bool takes_self1{};
    bool takes_self2{};

    if (def1.holds<DefFunction>()) {
        param_tids1 = contract_param_types(did1);
        return_tid1 = def1.as<DefFunction>().return_type;
        discardable1 = def1.as<DefFunction>().discardable;
        takes_self1 = def1.as<DefFunction>().takes_self;
    } else if (def1.holds<DefFunctionPrototype>()) {
        param_tids1 = def1.as<DefFunctionPrototype>().param_types;
        return_tid1 = def1.as<DefFunctionPrototype>().return_type;
        discardable1 = def1.as<DefFunctionPrototype>().discardable;
        takes_self1 = def1.as<DefFunctionPrototype>().takes_self;
    } else {
        return false;
    }
    if (def2.holds<DefFunction>()) {
        param_tids2 = contract_param_types(did2);
        return_tid2 = def2.as<DefFunction>().return_type;
        discardable2 = def2.as<DefFunction>().discardable;
        takes_self2 = def2.as<DefFunction>().takes_self;
    } else if (def2.holds<DefFunctionPrototype>()) {
        param_tids2 = def2.as<DefFunctionPrototype>().param_types;
        return_tid2 = def2.as<DefFunctionPrototype>().return_type;
        discardable2 = def2.as<DefFunctionPrototype>().discardable;
        takes_self2 = def2.as<DefFunctionPrototype>().takes_self;
    } else {
        return false;
    }

    if (def1.compt != def2.compt) {
        return false;
    }

    if (def1.pub != def2.pub) {
        return false;
    }

    if (discardable1 != discardable2) {
        return false;
    }

    if (param_tids1.len() != param_tids2.len()) {
        return false;
    }

    if ((return_tid1.has_value() && return_tid2.empty())
        || (return_tid1.empty() && return_tid2.has_value())) {
        return false;
    }

    if (return_tid1.has_value() && return_tid2.has_value()
        && !inferable_as_self(return_tid1.as_id(), return_tid2.as_id(), self_tid)) {
        return false;
    }

    return compatible_contract_params(param_tids1, param_tids2, self_tid,
                                      takes_self1 && takes_self2);
}

DiagRange Context::report_function_disagreement_with_contract(DefId contract_fn_proto_did,
                                                              DefId function_did, TypeId self_tid) {
    const Def& contracts_def = def(contract_fn_proto_did);
    const Def& fn_def = def(function_did);

    DiagLinker dlinker{*this};

    // contract's stuff
    IdSlice<TypeId> ct_param_tids;
    OptId<TypeId> ct_return_tid;
    bool ct_discardable{};

    // function's stuff
    IdSlice<TypeId> fn_param_tids;
    OptId<TypeId> fn_return_tid;
    bool fn_discarable{};

    if (contracts_def.holds<DefFunction>()) {
        ct_param_tids = contract_param_types(contract_fn_proto_did);
        ct_return_tid = contracts_def.as<DefFunction>().return_type;
        ct_discardable = contracts_def.as<DefFunction>().discardable;
    } else if (contracts_def.holds<DefFunctionPrototype>()) {
        ct_param_tids = contracts_def.as<DefFunctionPrototype>().param_types;
        ct_return_tid = contracts_def.as<DefFunctionPrototype>().return_type;
        ct_discardable = contracts_def.as<DefFunctionPrototype>().discardable;
    } else {
        return {};
    }
    if (fn_def.holds<DefFunction>()) {
        fn_param_tids = contract_param_types(function_did);
        fn_return_tid = fn_def.as<DefFunction>().return_type;
        fn_discarable = fn_def.as<DefFunction>().discardable;
    } else if (fn_def.holds<DefFunctionPrototype>()) {
        fn_param_tids = fn_def.as<DefFunctionPrototype>().param_types;
        fn_return_tid = fn_def.as<DefFunctionPrototype>().return_type;
        fn_discarable = fn_def.as<DefFunctionPrototype>().discardable;
    } else {
        return {};
    }

    if (contracts_def.compt && !fn_def.compt) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::should_be_declared_compt, diag_type::help,
            DiagnosticSymbolBeforeMessage{.sid = fn_def.name}));
    }
    if (!contracts_def.compt && fn_def.compt) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::should_not_be_declared_compt,
            diag_type::help, DiagnosticSymbolBeforeMessage{.sid = fn_def.name}));
    }

    if (ct_discardable && !fn_discarable) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::should_be_declared_discarable,
            diag_type::help, DiagnosticSymbolBeforeMessage{.sid = fn_def.name}));
    }
    if (!ct_discardable && fn_discarable) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::should_be_declared_non_discardable,
            diag_type::help, DiagnosticSymbolBeforeMessage{.sid = fn_def.name}));
    }

    if (ct_param_tids.len() != fn_param_tids.len()) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::only_message_value_is_meaningful,
            diag_type::note,
            DiagnosticContractFnExpectedButGotNumParams{
                .contract_fn_name = contracts_def.name,
                .expected_sid = symbol_id(std::to_string(ct_param_tids.len())),
                .got_sid = symbol_id(std::to_string(fn_param_tids.len())),
            }));
    } else {
        const auto takes_self = [](const Def& d) {
            return d.holds<DefFunction>() ? d.as<DefFunction>().takes_self
                                          : d.as<DefFunctionPrototype>().takes_self;
        };
        const bool both_take_self = takes_self(contracts_def) && takes_self(fn_def);
        for (HirSize i = 0; i < ct_param_tids.len(); ++i) {
            TypeId fn_tid = type_id(fn_param_tids.get(i));
            TypeId ct_tid = type_id(ct_param_tids.get(i));
            if (!inferable_as_self(without_binding_mut(fn_tid), without_binding_mut(ct_tid),
                                   self_tid)
                && !(both_take_self && i == 0
                     && receiver_satisfies_contract(ct_tid, fn_tid, self_tid))) {
                dlinker.link(emplace_diagnostic_with_message_value(
                    type(fn_tid).span, diag_code::only_message_value_is_meaningful, diag_type::note,
                    DiagnosticContractFnParamExpectedTyButGot{
                        .expected_tid = ct_tid, .got_tid = fn_tid, .arg_index = i}));
                dlinker.link(emplace_diagnostic_with_message_value(
                    type(fn_tid).span, diag_code::replace_with, diag_type::help,
                    DiagnosticCanonicalTypeAfterMessage{.tid = ct_tid}));
            }
        }
    }

    if (ct_return_tid.has_value() && fn_return_tid.empty()) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did),
            diag_code::does_not_have_return_type_but_contracts_function_does, diag_type::note,
            DiagnosticSymbolBeforeMessage{fn_def.name}));
    }

    if (ct_return_tid.empty() && fn_return_tid.has_value()) {
        dlinker.link(emplace_diagnostic_with_message_value(
            type(fn_return_tid.as_id()).span,
            diag_code::has_return_type_but_contracts_function_does_not, diag_type::note,
            DiagnosticSymbolBeforeMessage{fn_def.name}));
    }

    if (contracts_def.pub && !fn_def.pub) {
        dlinker.link(emplace_diagnostic_with_message_value(
            name_span_for_def(function_did), diag_code::should_not_be_declared_hid, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = fn_def.name}));
    }

    if (ct_return_tid.has_value() && fn_return_tid.has_value()
        && !inferable_as_self(ct_return_tid.as_id(), fn_return_tid.as_id(), self_tid)) {
        dlinker.link(emplace_diagnostic_with_message_value(
            type(fn_return_tid.as_id()).span, diag_code::only_message_value_is_meaningful,
            diag_type::note,
            DiagnosticContractFnExpectedRetTyButGot{.contract_fn_name = contracts_def.name,
                                                    .expected_return_tid = ct_return_tid.as_id(),
                                                    .got_return_tid = fn_return_tid.as_id()}));
        dlinker.link(emplace_diagnostic_with_message_value(
            type(fn_return_tid.as_id()).span, diag_code::replace_with, diag_type::help,
            DiagnosticCanonicalTypeAfterMessage{.tid = ct_return_tid.as_id()}));
    }
    return dlinker.range();
}

OptId<TypeId> Context::self_type_for_fn(ScopeId scope, const ast_stmt_fn_decl_t* fn_decl) {
    OptId<TypeId> maybe_self_type{};
    if (fn_decl->kw->type == TOK_MT) {
        auto maybe_did = look_up_type(scope, symbol_id<"Self">());

        if (maybe_did.has_value() && this->def(maybe_did.as_id()).holds<DefDeftype>()) {
            auto def = this->def(maybe_did.as_id());
            TypeId self_tid = def.as<DefDeftype>().type;
            const Span self_span = type(self_tid).span;
            self_tid
                = emplace_type(TypeDeftype{.true_type = self_tid, .definition = maybe_did.as_id()},
                               self_span, false);
            // make a reference
            maybe_self_type = emplace_ref(self_tid, fn_decl->is_mut, self_span);
        }
    }

    return maybe_self_type;
}

bool Context::struct_has_registered_contract(DefId struct_did, DefId contract_did) {
    const Def& contract_def = def(contract_did);
    if (!contract_def.holds<DefContract>()) {
        return false;
    }

    if (struct_did_to_contract_set_id.at(struct_did).has_value()) {
        return contract_set_for_struct_did(struct_did).contains(contract_did);
    }
    return false;
}

bool Context::type_has_registered_contract(TypeId tid, DefId contract_did) {
    TypeId canon_tid = try_decay(tid);
    if (const auto maybe_did = try_nominal_def_for_type(canon_tid)) {
        return struct_has_registered_contract(maybe_did.as_id(), contract_did);
    }
    const auto maybe_set_id = canon_tid_to_contract_set_id.at(type(canon_tid).canonical);
    return maybe_set_id.has_value()
           && contract_sets.at(maybe_set_id.as_id()).contains(contract_did);
}

bool Context::struct_has_contract(DefVisitor& def_visitor, DefId struct_did, DefId contract_did) {
    return struct_has_registered_contract(struct_did, contract_did)
           || (resolve_pending_impls_of(def_visitor, contract_did)
               && struct_has_registered_contract(struct_did, contract_did));
}

bool Context::type_has_contract(DefVisitor& def_visitor, TypeId tid, DefId contract_did) {
    return type_has_registered_contract(tid, contract_did)
           || (resolve_pending_impls_of(def_visitor, contract_did)
               && type_has_registered_contract(tid, contract_did));
}

void Context::begin_contract_impl_resolution(std::vector<std::pair<DefId, DefId>> origin_and_impl,
                                             std::vector<DefId> unkeyed_impls) {
    std::ranges::sort(origin_and_impl, {}, [](const auto& p) { return p.first.raw(); });
    pending_impls_by_contract_origin = std::move(origin_and_impl);
    unkeyed_pending_impls = std::move(unkeyed_impls);
    resolving_contract_impls = true;
}

void Context::end_contract_impl_resolution() {
    resolving_contract_impls = false;
    pending_impls_by_contract_origin.clear();
    unkeyed_pending_impls.clear();
}

DefId Context::contract_origin(DefId contract_did) const {
    return instance_to_generic_def.at(contract_did).get_or(contract_did);
}

bool Context::resolve_pending_impls_of(DefVisitor& def_visitor, DefId contract_did) {
    if (!resolving_contract_impls) {
        return false;
    }
    bool resolved_any = false;
    const auto try_resolve = [&](DefId impl_did) {
        const auto st = resol_state_of(impl_did);
        // in progress means it's what's asking (or a cycle), so leave it be
        if (st == Def::resol_state::resolved || st == Def::resol_state::in_progress
            || st == Def::resol_state::attempting_insantiation) {
            return;
        }
        def_visitor.visit_as_dependent(impl_did);
        resolved_any = true;
    };
    const auto origin = contract_origin(contract_did).raw();
    const auto [lo, hi] = std::ranges::equal_range(pending_impls_by_contract_origin, origin, {},
                                                   [](const auto& p) { return p.first.raw(); });
    for (const auto& [_, impl_did] : std::ranges::subrange(lo, hi)) {
        try_resolve(impl_did);
    }
    for (const DefId impl_did : unkeyed_pending_impls) {
        try_resolve(impl_did);
    }
    return resolved_any;
}

bool Context::type_is_copyable(TypeId tid) {
    const Type ty = type(tid);
    const auto vs = Ovld{
        [](const TypeBuiltin&) -> bool { return true; },
        [](const TypePtr&) -> bool { return true; },
        [](const TypeRef&) -> bool { return true; },
        [](const TypeSlice&) -> bool { return true; },
        [](const TypeFnPtr&) -> bool { return true; },
        [](const TypeVar&) -> bool { return true; },
        [this](const TypeDeftype& t) -> bool { return type_is_copyable(t.true_type); },
        [this](const TypeArr& t) -> bool { return type_is_copyable(t.inner); },
        [this](const TypeStruct& t) -> bool {
            return non_copyable_cause_for_def(t.def_id).empty();
        },
        [this](const TypeVariant& t) -> bool {
            return non_copyable_cause_for_def(t.def_id).empty();
        },
        [this](const TypeUnion& t) -> bool { return non_copyable_cause_for_def(t.def_id).empty(); },
    };
    return ty.visit(vs);
}

bool Context::type_allows_any_bits(TypeId tid) {
    // also resolves the defs it holds
    if (!type_is_copyable(tid)) {
        return false;
    }
    const auto members_allow_it = [this](DefId did) {
        for (const auto didx : ordered_defs_for(did)) {
            const ast_stmt_t* node = def_ast_node(def_id(didx));
            const auto maybe_var = def(didx).try_as<DefVariable>();
            if ((node && node->type == AST_STMT_VAR_INIT_DECL)
                || (maybe_var && !type_allows_any_bits(maybe_var->type_id))) {
                return false;
            }
        }
        return true;
    };
    const Type ty = type(tid);
    return ty.visit(Ovld{
        [](const TypeBuiltin& t) -> bool {
            return t.type != builtin_type::boolean && t.type != builtin_type::str
                   && t.type != builtin_type::nullpointer;
        },
        [](const TypePtr&) -> bool { return true; },
        [](const TypeRef&) -> bool { return false; },
        [](const TypeSlice&) -> bool { return false; },
        [](const TypeFnPtr&) -> bool { return false; },
        [](const TypeVariant&) -> bool { return false; },
        [](const TypeVar&) -> bool { return true; }, // reported elsewhere
        [this](const TypeDeftype& t) -> bool { return type_allows_any_bits(t.true_type); },
        [this](const TypeArr& t) -> bool { return type_allows_any_bits(t.inner); },
        [&](const TypeStruct& t) -> bool { return members_allow_it(t.def_id); },
        [&](const TypeUnion& t) -> bool { return members_allow_it(t.def_id); },
    });
}

OptId<DefId> Context::non_copyable_cause_for_def(DefId did) {
    if (def_to_non_copyable_cause.contains(did)) {
        return def_to_non_copyable_cause.at(did);
    }

    def_to_non_copyable_cause.insert(did, DefId{});

    DefVisitor def_visitor{*this};
    const DefId resolved_did = def_visitor.visit_and_resolve_if_needed(did);

    const auto first_non_copyable_member = [this](IdSlice<DefId> members) -> OptId<DefId> {
        for (const auto didx : members) {
            const DefId member_did = def_id(didx);
            const auto maybe_var = def(member_did).try_as<DefVariable>();
            if (maybe_var.has_value() && !type_is_copyable(maybe_var.value().type_id)) {
                return member_did;
            }
        }
        return {};
    };

    OptId<DefId> cause{};
    const auto maybe_destruct_did = destruct_contract_did();
    if (maybe_destruct_did.has_value()
        && struct_has_contract(def_visitor, resolved_did, maybe_destruct_did.as_id())) {
        cause = resolved_did;
    } else if (const auto maybe_struct = def(resolved_did).try_as<DefStruct>()) {
        cause = first_non_copyable_member(maybe_struct.value().ordered_members);
    } else if (const auto maybe_variant = def(resolved_did).try_as<DefVariant>()) {
        for (const auto didx : maybe_variant.value().ordered_members) {
            const auto maybe_field = def(def_id(didx)).try_as<DefVariantField>();
            if (!maybe_field.has_value()) {
                continue;
            }
            cause = first_non_copyable_member(maybe_field.value().members);
            if (cause.has_value()) {
                break;
            }
        }
    } else if (const auto maybe_union = def(resolved_did).try_as<DefUnion>()) {
        cause = first_non_copyable_member(maybe_union.value().ordered_members);
    }

    def_to_non_copyable_cause.insert(did, cause.has_value() ? cause.as_id() : DefId{});
    return cause;
}

Context::ContractSet& Context::contract_set_for_struct_did(DefId struct_did) {
    const auto maybe_set_id = struct_did_to_contract_set_id.at(struct_did);
    // one doesn't already exist, so make one
    if (maybe_set_id.empty()) {
        const auto set_id = contract_sets.emplace_and_get_id(contract_set_arena);
        struct_did_to_contract_set_id.insert(struct_did, set_id);
        return contract_sets.at(set_id);
    }
    return contract_sets.at(maybe_set_id.as_id());
}

std::pair<Context::ContractSet&, ScopeId>
Context::contract_set_and_method_scope_for_type(TypeId tid, Span span) {
    if (const auto maybe_did = try_nominal_def_for_type(tid)) {
        return {contract_set_for_struct_did(maybe_did.as_id()), scope_for_def(maybe_did.as_id())};
    }
    const Type& ty = type(tid);
    if (const auto maybe_set_id = canon_tid_to_contract_set_id.at(ty.canonical)) {
        return {contract_sets.at(maybe_set_id.as_id()),
                canon_tid_to_method_scope.at(ty.canonical).as_id()};
    }
    const auto set_id = contract_sets.emplace_and_get_id(contract_set_arena);
    const ScopeId scope = make_scope(std::nullopt, span);
    const CanonicalTypeId other_mut_canon = type(emplace_type(ty.value, span, !ty.mut)).canonical;
    for (const CanonicalTypeId canon : {ty.canonical, other_mut_canon}) {
        canon_tid_to_contract_set_id.insert(canon, set_id);
        canon_tid_to_method_scope.insert(canon, scope);
    }
    return {contract_sets.at(set_id), scope};
}

bool Context::inferable_as_self(TypeId tid1, TypeId tid2, TypeId self_tid) {
    const Type* t1 = &type(tid1);
    const Type* t2 = &type(tid2);
    if (t1->mut != t2->mut) {
        return false;
    }

    // guard mismatched references
    if ((t1->holds<TypeRef>() || t2->holds<TypeRef>()) && !t1->holds_same_variant_type(*t2)) {
        return false;
    }

    const TypeId tid1_canonical = try_decay(tid1);
    const TypeId tid2_canonical = try_decay(tid2);
    t1 = &type(tid1_canonical);
    t2 = &type(tid2_canonical);

    // bound by try_satisfy_contract
    if (try_associated_type(tid1_canonical) || try_associated_type(tid2_canonical)) {
        return true;
    }

    const auto is_self = [this, self_tid](TypeId tid) {
        const Type& ty = type(tid);
        const Type& self_ty = type(self_tid);
        return ty.canonical == self_ty.canonical
               || (ty.mut != self_ty.mut
                   && type(emplace_type(ty.value, ty.span, self_ty.mut)).canonical
                          == self_ty.canonical);
    };
    if (t1->holds<TypeVar>() && !is_self(tid2_canonical)) {
        return false;
    }
    if (t2->holds<TypeVar>() && !is_self(tid1_canonical)) {
        return false;
    }
    return type_inferable_as(tid1, tid2);
}

[[nodiscard]] OptId<ExecId> Context::try_default_value_for_type(TypeId tid, Span span,
                                                                const bool compt) {
    const Type ty = type(tid);

    if (ty.holds<TypeRef>()) {
        emplace_diagnostic(span, diag_code::reference_does_not_have_an_explicit_initializer,
                           diag_type::error);
        return {};
    }

    if (ty.holds<TypeBuiltin>()) {
        return default_value_for_builtin_type(ty.as<TypeBuiltin>());
    }
    // default for ptr is just null
    if (ty.holds<TypePtr>()) {
        return emplace_compt_exec(ExecConst{nullptr}, Span::generated());
    }
    // empty slice, this is only fine when the inner type isn't mut
    if (ty.holds<TypeSlice>() && !type(ty.as<TypeSlice>().inner).mut) {
        const ExecId empty = emplace_compt_exec(
            ExecListLiteral{.elems = {}, .elem_type_id = ty.as<TypeSlice>().inner},
            Span::generated());
        if (compt) {
            return empty;
        }
        return emplace_exec(ExecSlice{.base = empty, .range = {}, .slice_tid = tid},
                            Span::generated());
    }

    // tuple of each member's default
    if (ty.holds<TypeStruct>() && ty.as<TypeStruct>().anonymous) {
        const DefId struct_did = ty.as<TypeStruct>().def_id;
        llvm::SmallVector<ExecId> member_inits{};
        bool all_compt = true;
        for (const auto didx : def(struct_did).as<DefStruct>().ordered_members) {
            const auto maybe_eid
                = try_default_value_for_type(def(didx).as<DefVariable>().type_id, span, compt);
            if (maybe_eid.empty()) {
                return {};
            }
            member_inits.push_back(maybe_eid.as_id());
            all_compt &= exec(maybe_eid.as_id()).compt;
        }
        return emplace_exec(ExecStructInit{.member_inits = freeze_id_vec(member_inits),
                                           .struct_def_id = struct_did,
                                           .anonymous = true},
                            span, compt || all_compt);
    }

    // try contract-based defaults
    return default_value_for_type_using_default_contract(tid, span, compt);
}

[[nodiscard]] ExecId Context::default_value_for_builtin_type(TypeBuiltin ty) {
    const Span s = Span::generated();
    switch (ty.type) {
    case builtin_type::u8:
        return emplace_compt_exec(ExecConst{static_cast<u8>(0)}, s);
    case builtin_type::i8:
        return emplace_compt_exec(ExecConst{static_cast<i8>(0)}, s);
    case builtin_type::u16:
        return emplace_compt_exec(ExecConst{static_cast<u16>(0)}, s);
    case builtin_type::i16:
        return emplace_compt_exec(ExecConst{static_cast<i16>(0)}, s);
    case builtin_type::u32:
        return emplace_compt_exec(ExecConst{static_cast<u32>(0)}, s);
    case builtin_type::i32:
        return emplace_compt_exec(ExecConst{static_cast<i32>(0)}, s);
    case builtin_type::u64:
        return emplace_compt_exec(ExecConst{static_cast<u64>(0)}, s);
    case builtin_type::i64:
        return emplace_compt_exec(ExecConst{static_cast<i64>(0)}, s);
    case builtin_type::f32:
        return emplace_compt_exec(ExecConst{0.0f}, s);
    case builtin_type::f64:
        return emplace_compt_exec(ExecConst{0.0}, s);
    case builtin_type::voidd:
        return emplace_compt_exec(ExecConst{static_cast<u8>(0)},
                                  s); // zero byte seems reasonable, this shouldn't
                                      // really matter or be used, though
    case builtin_type::str:
        return emplace_compt_exec(ExecConst{symbol_id<"">()}, s); // empty string
    case builtin_type::nullpointer:
        return emplace_compt_exec(ExecConst{nullptr}, s);
    case builtin_type::boolean:
        return emplace_compt_exec(ExecConst{false}, s);
    }
    std::unreachable();
}

[[nodiscard]] OptId<ExecId>
Context::default_value_for_type_using_default_contract(TypeId tid, Span span, const bool compt) {
    const auto maybe_default_did = look_up_type(root_scope(), symbol_id<"Default">());

    // for resolving stuff if needed
    DefVisitor def_visitor{*this};

    if (!maybe_default_did.has_value()
        || !def(def_visitor.visit_and_resolve_if_needed(maybe_default_did.as_id()))
                .holds<DefContract>()) {
        return {}; // something's messed up (this shouldn't happen since Default is intrinsic)
    }

    const DefId default_did = maybe_default_did.as_id();

    // some arrays can be left uninitialized (e.g. scratch buffers), and `var` is reported elsewhere
    if (TypeTransformer<TypeContainsVar>{*this}(tid)
        || (type(tid).holds<TypeArr>() && type_allows_any_bits(tid))) {
        return {};
    }

    if (!def_visitor.type_has_or_gains_contract(tid, default_did, false)) {
        emplace_diagnostic_with_message_value(
            span, diag_code::does_not_have_contract_default_so_an_initial_value_is_needed,
            diag_type::error, DiagnosticTypeBeforeMessage{.tid = tid});
        return {};
    }

    // from here, not properly satisfying `Default` is a separate (already reported) issue
    const auto maybe_scope = try_scope_for_type(tid);
    const auto maybe_fn_did = maybe_scope.empty()
                                  ? OptId<DefId>{}
                                  : look_up_variable(maybe_scope.as_id(), symbol_id<"default">());
    if (maybe_fn_did.empty()) {
        return {};
    }

    const auto fn_did = try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_fn_did.as_id()));

    if (!def(fn_did).holds<DefFunction>()) {
        return {};
    }

    const DefFunction fn_def = def(fn_did).as<DefFunction>();

    // the default function shouldn't take args since it's `default()`
    if (fn_def.params.len()) {
        return {};
    }

    if (!fn_def.return_type.has_value()
        || !assignable_from_type_to(fn_def.return_type.as_id(), tid)) {
        return {};
    }

    if (!compt && !def(fn_did).compt) {
        return emplace_exec(
            ExecFnCall{.callee = emplace_fn_ptr_exec(*this, fn_did, span), .args = {}}, span);
    }

    const llvm::SmallVector<ExecId, 1> no_args{};
    return ComptExprSolver{*this, def_visitor}.try_compt_fn_call(fn_did, no_args,
                                                                 diagnostic_count());
}

[[nodiscard]] OptId<ScopeId> Context::try_scope_for_type(TypeId tid) {
    const TypeId decayed = try_decay(tid);
    if (const auto maybe_did = try_nominal_def_for_type(decayed)) {
        return scope_for_def(maybe_did.as_id());
    }
    return canon_tid_to_method_scope.at(type(decayed).canonical);
}

OptId<DefId> Context::try_invoke_method(DefVisitor& def_visitor, TypeId tid) {
    const auto maybe_methods = try_scope_for_type(tid);
    if (maybe_methods.empty()) {
        return {};
    }
    const auto maybe_did = look_up_local_variable(maybe_methods.as_id(), symbol_id<"invoke">());
    if (maybe_did.empty()) {
        return {};
    }
    const DefId did = try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_did.as_id()));
    return def(did).holds_any_of<DefFunction, DefGenericFunction>() ? did : OptId<DefId>{};
}

OptId<DefId> Context::try_nominal_def_for_type(TypeId tid) const {
    const Type& t = type(tid);
    if (t.holds<TypeStruct>() && t.as<TypeStruct>().anonymous) {
        return {};
    }
    return try_def_for_type(tid);
}

OptId<DefId> Context::destruct_contract_did() {
    const auto maybe_did = look_up_type(root_scope(), symbol_id<"Destruct">());
    if (maybe_did.empty()) {
        return {};
    }
    return DefVisitor{*this}.visit_and_resolve_if_needed(maybe_did.as_id());
}

bool Context::type_matches_struct_def(TypeId tid, DefId did) {
    const TypeId canon_tid = this->try_decay(tid);
    const Type& ty = type(canon_tid);
    if (!ty.holds<TypeStruct>()) {
        return false;
    }
    return ty.as<TypeStruct>().def_id == did; // only matches if did is also a struct, of course
}

OptId<DefId> Context::try_def_for_type(TypeId tid) const {
    const Type& t = type(tid);
    if (t.holds<TypeStruct>()) {
        return t.as<TypeStruct>().def_id;
    }
    if (t.holds<TypeVariant>()) {
        return t.as<TypeVariant>().def_id;
    }
    if (t.holds<TypeUnion>()) {
        return t.as<TypeUnion>().def_id;
    }
    return {};
}

OptId<DefId> Context::try_def_for_exec(ExecId eid) const {
    const auto vs = Ovld{
        [](const ExecVariable& e) -> OptId<DefId> { return e.def_id; },
        [this](const ExecDeref& e) -> OptId<DefId> {
            return e.read ? OptId<DefId>{} : try_def_for_exec(e.dereferenced);
        },
        [this](const ExecBorrow& e) -> OptId<DefId> { return try_def_for_exec(e.borrowee); },
        [this](const ExecMemberAccess& e) -> OptId<DefId> { return try_def_for_exec(e.owner); },
        [this](const ExecAssignment& e) -> OptId<DefId> { return try_def_for_exec(e.lhs); },
        [this](const ExecSubscript& e) -> OptId<DefId> { return try_def_for_exec(e.base); },
        [this](const ExecSlice& e) -> OptId<DefId> { return try_def_for_exec(e.base); },
        [this](const ExecFnCall& e) -> OptId<DefId> { return try_def_for_exec(e.callee); },
        [](const ExecFnPtr& e) -> OptId<DefId> { return e.func_def_id; },
        OvldDefault<OptId<DefId>>{},
    };
    return exec(eid).visit(vs);
}

OptId<GenericArgIdSliceId> Context::generic_args_for_def(DefId did) const {
    const Def& d = def(did);
    if (d.holds<DefFunction>()) {
        return d.as<DefFunction>().maybe_generic_args;
    }
    if (d.holds<DefVariant>()) {
        return d.as<DefVariant>().maybe_generic_args;
    }
    if (d.holds<DefStruct>()) {
        return d.as<DefStruct>().maybe_generic_args;
    }
    if (d.holds<DefContract>()) {
        return d.as<DefContract>().maybe_generic_args;
    }

    return {};
}

CanonicalGenericArgsIdMapId Context::make_generic_args_map_and_get_id() {
    return this->canonical_generic_args_id_to_def_id_map.emplace_and_get_id(
        canonical_generic_args_table_arena);
}

InlineIdMap<CanonicalGenericArgsId, DefId>&
Context::generic_args_map(CanonicalGenericArgsIdMapId id) {
    return this->canonical_generic_args_id_to_def_id_map.at(id);
}

OptId<DefId> Context::linear_name_match_in_def_slice(IdSlice<DefId> defs, SymbolId name) const {
    for (auto didx = defs.begin(); didx != defs.end(); didx++) {
        if (def(didx).name == name) {
            return def_id(didx);
        }
    }
    return {};
}

OptId<LayoutId> Context::try_layout_for_canon_type(CanonicalTypeId canon_tid) const {
    return canon_type_ids_to_layout_ids.at(canon_tid);
}

OptId<DefId> Context::find_main_function() {
    return look_up_variable(root_scope(), symbol_id<"main">());
}

LayoutId Context::layout_id_for_type(TypeId tid) {
    return find_or_calculate_layout_for_type(*this, tid);
}

Layout Context::layout_for_type(TypeId tid) { return layouts.at(layout_id_for_type(tid)); }

OptId<DefId> Context::try_held_def_for_type(TypeId tid) const {
    while (true) {
        const Type& ty = type(tid);
        if (ty.holds<TypeArr>()) {
            tid = ty.as<TypeArr>().inner;
        } else if (ty.holds<TypeDeftype>()) {
            tid = ty.as<TypeDeftype>().true_type;
        } else {
            break;
        }
    }
    return try_def_for_type(tid);
}

bool Context::type_is_poisoned_aggregate(TypeId tid) const {
    const auto maybe_did = try_held_def_for_type(tid);
    return maybe_did.has_value() && is_poisoned_aggregate(maybe_did.as_id());
}

void Context::put_layout_for_canon_type(CanonicalTypeId canon_tid, LayoutId lay_id) {
    canon_type_ids_to_layout_ids.insert(canon_tid, lay_id);
}

[[nodiscard]] std::optional<HirSize> Context::pack_param_index(DefId func_did) {
    const ast_stmt_t* node = def_ast_node(func_did);
    if (!node || node->type != AST_STMT_FN_DECL) {
        return std::nullopt;
    }
    const ast_slice_of_params_t params = node->stmt.fn_decl->params;
    if (params.len == 0 || !params.start[params.len - 1]->pack) {
        return std::nullopt;
    }
    return params.len - 1;
}

[[nodiscard]] IdSlice<TypeId> Context::contract_param_types(DefId func_did) {
    const Def& d = def(func_did);
    if (d.holds<DefFunctionPrototype>()) {
        return d.as<DefFunctionPrototype>().param_types; // expanded when resolved
    }
    const DefFunction& fn = d.as<DefFunction>();
    if (fn.poisoned() || !pack_param_index(func_did).has_value()) {
        return fn.param_types;
    }
    const HirSize pack_idx = fn.param_types.len() - 1; // a pack is always last
    const Type& pack_ty = type(try_decay(type_id(fn.param_types.get(pack_idx))));
    if (!pack_ty.holds<TypeStruct>()) {
        return fn.param_types; // poisoned
    }
    llvm::SmallVector<TypeId> tids{};
    for (HirSize i = 0; i < pack_idx; ++i) {
        tids.push_back(type_id(fn.param_types.get(i)));
    }
    for (const auto didx : def(pack_ty.as<TypeStruct>().def_id).as<DefStruct>().ordered_members) {
        tids.push_back(def(didx).as<DefVariable>().type_id);
    }
    return freeze_id_vec(tids);
}

[[nodiscard]] bool Context::param_binds_generic(DefId func_did, SymbolId param_name) {
    const ast_stmt_t* node = def_ast_node(func_did);
    if (!node || node->type != AST_STMT_FN_DECL || !node->stmt.fn_decl->is_generic) {
        return false;
    }
    const ast_slice_of_generic_params_t gen_params = node->stmt.fn_decl->generic_params;
    for (size_t i = 0; i < gen_params.len; ++i) {
        const ast_generic_parameter_t* gp = gen_params.start[i];
        if (gp->tag == AST_GENERIC_PARAM_VAR && gp->param.generic_var->name
            && symbol_id(gp->param.generic_var->name) == param_name) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] OptId<DeductionGuideId> Context::try_deduction_guide_for_function(
    const ast_stmt_fn_decl_t* stmt, IdSlice<GenericParamId> gen_params, bool thru_return_type) {
    return try_deduction_guide_for_params(stmt->params, gen_params, false, nullptr,
                                          thru_return_type ? stmt->return_type : nullptr);
}

[[nodiscard]] const ast_stmt_t* Context::find_generic_variant_field_decl(DefId generic_variant_did,
                                                                         SymbolId field_sid) {
    const ast_slice_of_stmts_t fields = def_ast_node(generic_variant_did)->stmt.variant_decl.fields;
    for (size_t i = 0; i < fields.len; ++i) {
        if (fields.start[i]->type == AST_STMT_VARIANT_FIELD_DECL
            && symbol_id(fields.start[i]->stmt.variant_field_decl.name) == field_sid) {
            return fields.start[i];
        }
    }
    return nullptr;
}

[[nodiscard]] const ast_stmt_fn_decl_t*
Context::find_generic_struct_static_fn_decl(DefId generic_struct_did, SymbolId fn_sid) {
    const ast_slice_of_stmts_t fields = def_ast_node(generic_struct_did)->stmt.struct_decl.fields;
    for (size_t i = 0; i < fields.len; ++i) {
        const ast_stmt_t* stmt = fields.start[i];
        if (stmt->type == AST_STMT_VISIBILITY_MODIFIER) {
            stmt = stmt->stmt.vis_modifier.stmt;
        }
        if (stmt->type != AST_STMT_FN_DECL) {
            continue;
        }
        const ast_stmt_fn_decl_t* fn_decl = stmt->stmt.fn_decl;
        if (fn_decl->kw->type == TOK_FN && fn_decl->name.len == 1
            && symbol_id(fn_decl->name.start[0]) == fn_sid) {
            return fn_decl;
        }
    }
    return nullptr;
}

[[nodiscard]] bool Context::array_len_names(const ast_type_t* type, SymbolId sid) {
    if (type->tag != AST_TYPE_ARR || !type->type.arr.size_expr
        || type->type.arr.size_expr->type != AST_EXPR_ID) {
        return false;
    }
    const auto id_slice = type->type.arr.size_expr->expr.id.slice;
    return id_slice.len == 1 && symbol_id(id_slice.start[0]) == sid;
}

[[nodiscard]] bool Context::type_mentions_any(const ast_type_t* type,
                                              llvm::ArrayRef<SymbolId> names) {
    return std::any_of(type->first, type->last + 1, [&](token_t& tkn) {
        return tkn.type == TOK_VAR
               || (tkn.type == TOK_IDENTIFIER && llvm::is_contained(names, symbol_id(&tkn)));
    });
}

[[nodiscard]] OptId<DeductionGuideId>
Context::try_deduction_guide_for_type(const ast_type_t* type, IdSlice<GenericParamId> gen_params) {
    if (!type) {
        return {};
    }
    llvm::SmallVector<DeductionStepId> deduction_steps;
    for (auto gen_param_idx = gen_params.begin(); gen_param_idx != gen_params.end();
         ++gen_param_idx) {
        const auto maybe_ded_step = recursive_deduction_step_helper_for_params(
            DeductionStep{}, ast_slice_of_params_t{}, type, this->gen_param(gen_param_idx).name);
        if (maybe_ded_step.empty()) {
            return {};
        }
        deduction_steps.push_back(maybe_ded_step.as_id());
    }
    return deduction_guides.emplace_and_get_id(freeze_id_vec(deduction_steps));
}

[[nodiscard]] llvm::SmallVector<StructDeftype, 4> Context::deftypes_in_struct(DefId struct_did) {
    llvm::SmallVector<StructDeftype, 4> aliases;
    const auto fields = def_ast_node(struct_did)->stmt.struct_decl.fields;
    for (const ast_stmt_t* stmt : llvm::ArrayRef(fields.start, fields.len)) {
        if (stmt->type == AST_STMT_VISIBILITY_MODIFIER) {
            stmt = stmt->stmt.vis_modifier.stmt;
        }
        const ast_expr_t* aliased
            = stmt->type == AST_STMT_DEFTYPE ? stmt->stmt.deftype.aliased_type_expr : nullptr;
        if (aliased && aliased->type == AST_EXPR_TYPE) {
            aliases.emplace_back(symbol_id(stmt->stmt.deftype.alias_id),
                                 aliased->expr.type_expr.type);
        }
    }
    return aliases;
}

[[nodiscard]] OptId<DeductionGuideId> Context::try_deduction_guide_for_params(
    ast_slice_of_params_t params, IdSlice<GenericParamId> gen_params, bool self_is_generic,
    const GuideSurroundings* surroundings, const ast_type_t* return_type) {
    if (!params.len) {
        return {};
    }
    const auto aliases = surroundings ? deftypes_in_struct(surroundings->generic_struct)
                                      : llvm::SmallVector<StructDeftype, 4>{};
    const GuideDeftypes deftypes{aliases, static_cast<HirSize>(aliases.size())};

    llvm::SmallVector<DeductionStepId> deduction_steps;
    for (auto gen_param_idx = gen_params.begin(); gen_param_idx != gen_params.end();
         ++gen_param_idx) {
        SymbolId sid = this->gen_param(gen_param_idx).name;
        DeductionStep step{};
        if (this->gen_param(gen_param_idx).holds<GenericParamVariable>()) {
            bool bound = false;
            for (HirSize i = 0; i < params.len; ++i) {
                if (params.start[i]->name && symbol_id(params.start[i]->name) == sid) {
                    deduction_steps.push_back(this->deduction_steps.emplace_and_get_id(
                        DeductionStep{.order_idx = i, .sub_idx = DeductionStep::ARG_VALUE}));
                    bound = true;
                    break;
                }
            }
            if (bound) {
                continue;
            }
        }
        // we know params.len >= 1
        auto maybe_ded_step = recursive_deduction_step_helper_for_params(
            step, params, params.start[0]->type, sid, false,
            self_is_generic ? gen_params : IdSlice<GenericParamId>{}, deftypes);
        if (maybe_ded_step.empty() && surroundings) {
            maybe_ded_step = try_deduction_step_thru_bounds(params, sid, *surroundings, deftypes);
        }
        if (maybe_ded_step.empty() && return_type) {
            maybe_ded_step = recursive_deduction_step_helper_for_params(
                DeductionStep{.order_idx = static_cast<HirSize>(params.len)},
                ast_slice_of_params_t{}, return_type, sid, true);
        }
        if (maybe_ded_step.empty()) {
            return {};
        }
        deduction_steps.push_back(maybe_ded_step.as_id());
    }

    return deduction_guides.emplace_and_get_id(freeze_id_vec(deduction_steps));
}

[[nodiscard]] OptId<DeductionStepId> Context::recursive_deduction_step_helper_for_params(
    DeductionStep step, ast_slice_of_params_t params, const ast_type_t* curr_type, SymbolId sid,
    bool nested, IdSlice<GenericParamId> self_params, GuideDeftypes deftypes) {
    const auto nested_type = [this, &step, sid, &params, self_params, deftypes] [[nodiscard]] (
                                 const ast_type_t* nested_type) -> OptId<DeductionStepId> {
        const OptId<DeductionStepId> maybe_nested = recursive_deduction_step_helper_for_params(
            DeductionStep{}, params, nested_type, sid, true, self_params,
            deftypes); // nested = true
        if (maybe_nested.has_value()) {
            step.next = maybe_nested;
            return deduction_steps.emplace_and_get_id(step);
        }
        // nested was unsuccessful, so return none
        return {};
    };

    // tries to get the canonical_base
    const auto* canon_base_type = curr_type->canonical_base;
    const auto* curr = curr_type;
    while (curr != canon_base_type) {
        if (array_len_names(curr, sid)) {
            step.sub_idx = DeductionStep::ARRAY_LEN;
            return deduction_steps.emplace_and_get_id(step);
        }
        curr = type_try_inner(curr);
        if (!curr) {
            break;
        }
        ++step.depth;
    }

    switch (canon_base_type->tag) {
    case AST_TYPE_BASE: {
        const auto id_slice = canon_base_type->type.base.id;
        if (id_slice.len != 1) {
            break;
        }
        const SymbolId base_sid = symbol_id(id_slice.start[0]);
        if (base_sid == sid) {
            return deduction_steps.emplace_and_get_id(step);
        }
        if (base_sid == symbol_id<"Self">()) {
            for (auto it = self_params.begin(); it != self_params.end(); ++it) {
                if (gen_param(it).name == sid) {
                    step.next = deduction_steps.emplace_and_get_id(DeductionStep{});
                    return deduction_steps.emplace_and_get_id(step);
                }
                ++step.sub_idx;
            }
        } else if (deftypes.max_nested) {
            for (const auto& [alias_sid, aliased] : deftypes.aliases) {
                if (alias_sid == base_sid) {
                    return recursive_deduction_step_helper_for_params(
                        step, params, aliased, sid, nested, self_params,
                        {deftypes.aliases, deftypes.max_nested - 1});
                }
            }
        }
        break;
    }
    case AST_TYPE_GENERIC: {
        if (const auto maybe_nested = try_deduction_step_into_generic_args(
                step, params, canon_base_type->type.generic.generic_args, sid, self_params,
                deftypes)) {
            return maybe_nested;
        }
        break;
    }
    case AST_TYPE_FN_PTR: {
        if (canon_base_type->type.fn_ptr.return_type) {
            step.sub_idx = DeductionStep::RETURN_TYPE;
            const auto maybe_nested = nested_type(canon_base_type->type.fn_ptr.return_type);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            step.sub_idx = 0; // reset since return type failed
        }

        const ast_slice_of_types_t fn_params = canon_base_type->type.fn_ptr.param_types;
        for (size_t i = 0; i < fn_params.len; ++i) {
            step.pack = canon_base_type->type.fn_ptr.pack && i + 1 == fn_params.len;
            const auto maybe_nested = nested_type(fn_params.start[i]);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            ++step.sub_idx;
        }
        step.pack = false;
        break;
    }

    case AST_TYPE_ANON_STRUCT: {
        for (size_t i = 0; i < canon_base_type->type.anon_struct.types.len; ++i) {
            const ast_type_t* sub_type = canon_base_type->type.anon_struct.types.start[i];
            const auto maybe_nested = nested_type(sub_type);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            ++step.sub_idx;
        }
        break;
    }
    // not deducible through
    case AST_TYPE_STRUCT_APPLY_GENERIC:
        // these should never be canonical bases
    case AST_TYPE_REF_PTR:
    case AST_TYPE_ARR:
    case AST_TYPE_SLICE:
    case AST_TYPE_TYPEOF:
    case AST_TYPE_DECAY:
    case AST_TYPE_FN_PTR_PART:
    case AST_TYPE_STRUCT_AT:
    case AST_TYPE_INVALID:
        break;
    }

    // if we're not nested, try the next param
    if (!nested) {
        ++step.order_idx;
        step.depth = 0;
        step.sub_idx = 0;
        // base case (no more params to try)
        if (step.order_idx >= params.len) {
            return {};
        }
        return recursive_deduction_step_helper_for_params(
            step, params, params.start[step.order_idx]->type, sid, false, self_params, deftypes);
    }
    return {};
}

[[nodiscard]] OptId<DeductionStepId> Context::try_deduction_step_into_generic_args(
    DeductionStep step, ast_slice_of_params_t params, ast_slice_of_generic_args_t gen_args,
    SymbolId sid, IdSlice<GenericParamId> self_params, GuideDeftypes deftypes) {
    for (size_t i = 0; i < gen_args.len; ++i) {
        const ast_generic_arg_t* arg = gen_args.start[i];

        // poison guard
        if (!arg->valid) {
            continue;
        }

        // try nested
        switch (arg->tag) {
        case AST_GENERIC_ARG_TYPE: {
            const auto maybe_nested = recursive_deduction_step_helper_for_params(
                DeductionStep{}, params, arg->arg.type, sid, true, self_params, deftypes);
            if (maybe_nested.has_value()) {
                step.next = maybe_nested;
                return deduction_steps.emplace_and_get_id(step);
            }
            break;
        }
        case AST_GENERIC_ARG_EXPR: {
            const ast_expr_t* expr = arg->arg.expr;
            // hit on this type
            if (expr->type == AST_EXPR_ID && expr->expr.id.slice.len == 1
                && symbol_id(expr->expr.id.slice.start[0]) == sid) {
                step.next = deduction_steps.emplace_and_get_id(DeductionStep{});
                return deduction_steps.emplace_and_get_id(step);
            }
            break;
        }
        }

        // bump the sub-index as we go thru our subtypes within these generic args
        ++step.sub_idx;
    }
    return {};
}

[[nodiscard]] OptId<DeductionStepId>
Context::try_deduction_step_thru_bounds(ast_slice_of_params_t params, SymbolId sid,
                                        const GuideSurroundings& surroundings,
                                        GuideDeftypes deftypes) {
    const DefId struct_did = surroundings.generic_struct;
    for (const ast_generic_parameter_t* gen_param :
         llvm::ArrayRef(surroundings.bounds.start, surroundings.bounds.len)) {
        if (gen_param->tag != AST_GENERIC_PARAM_TYPE || !gen_param->param.generic_type->valid) {
            continue;
        }
        const ast_slice_of_exprs_t contracts = gen_param->param.generic_type->contract_ids;
        for (const ast_expr_t* contract : llvm::ArrayRef(contracts.start, contracts.len)) {
            if (contract->type != AST_EXPR_GENERIC_ID) {
                continue;
            }
            // where `sid` sits in the contract's args, then where the bounded param sits in ours
            const auto maybe_in_contract = try_deduction_step_into_generic_args(
                DeductionStep{}, params, contract->expr.generic_id.args, sid, {}, deftypes);
            if (maybe_in_contract.empty()) {
                continue;
            }
            const auto maybe_bound = recursive_deduction_step_helper_for_params(
                DeductionStep{}, params, params.start[0]->type,
                symbol_id(gen_param->param.generic_type->id), false, {}, deftypes);
            const auto maybe_contract_did
                = maybe_bound.empty()
                      ? OptId<DefId>{}
                      : look_up_scoped_type(containing_scope(struct_did),
                                            symbol_slice(contract->expr.generic_id.slice),
                                            Span{*this, def(struct_did).span.file_id, contract});
            if (maybe_contract_did.empty()
                || !def(maybe_contract_did.as_id()).holds<DefGenericContract>()) {
                continue;
            }
            DeductionStep hop = deduction_step(maybe_in_contract.as_id());
            hop.contract = maybe_contract_did;
            return splice_deduction_step(maybe_bound.as_id(), hop);
        }
    }
    return {};
}

[[nodiscard]] DeductionStepId Context::splice_deduction_step(DeductionStepId chain,
                                                             DeductionStep tail) {
    DeductionStep step = deduction_step(chain);
    if (step.next.empty()) {
        tail.order_idx = step.order_idx;
        tail.depth = step.depth;
        return deduction_steps.emplace_and_get_id(tail);
    }
    step.next = splice_deduction_step(step.next.as_id(), tail);
    return deduction_steps.emplace_and_get_id(step);
}

[[nodiscard]] OptId<GenericArgIdSliceId> Context::try_contract_gen_args(DefVisitor& def_visitor,
                                                                        TypeId tid,
                                                                        DefId generic_contract_did,
                                                                        bool any) {
    (void)resolve_pending_impls_of(def_visitor, generic_contract_did);
    const TypeId canon_tid = try_decay(tid);
    const auto maybe_nominal_did = try_nominal_def_for_type(canon_tid);
    if (maybe_nominal_did.has_value()) {
        def_visitor.visit_and_resolve_if_needed(maybe_nominal_did.as_id());
    }
    const auto maybe_set_id = maybe_nominal_did.has_value()
                                  ? struct_did_to_contract_set_id.at(maybe_nominal_did.as_id())
                                  : canon_tid_to_contract_set_id.at(type(canon_tid).canonical);
    OptId<GenericArgIdSliceId> found{};
    bool unique = true;
    if (maybe_set_id.has_value()) {
        contract_sets.at(maybe_set_id.as_id()).for_each([&](auto entry) {
            const DefId contract_did = entry.key();
            if (!entry.val().has_value() || contract_origin(contract_did) != generic_contract_did) {
                return true;
            }
            unique = found.empty();
            found = def(contract_did).as<DefContract>().maybe_generic_args;
            return unique;
        });
    }
    if (!unique && !any) {
        return {};
    }
    return found.has_value()
               ? found
               : try_infer_contract_gen_args(def_visitor, canon_tid, generic_contract_did);
}

[[nodiscard]] OptId<GenericArgIdSliceId>
Context::try_infer_contract_gen_args(DefVisitor& def_visitor, TypeId tid,
                                     DefId generic_contract_did) {
    const TypeId self_tid = with_mut(tid, false);
    const ScopeId method_scope
        = contract_set_and_method_scope_for_type(self_tid, type(self_tid).span).second;
    const auto gen_params = def(generic_contract_did).as<DefGenericContract>().generic_params;
    if (gen_params.is_empty()) {
        return {}; // already reported
    }
    const auto protos = def_ast_node(generic_contract_did)->stmt.contract_decl.fields;
    for (const ast_stmt_t* stmt : llvm::ArrayRef(protos.start, protos.len)) {
        if (stmt->type == AST_STMT_VISIBILITY_MODIFIER) {
            stmt = stmt->stmt.vis_modifier.stmt;
        }
        if (stmt->type != AST_STMT_FN_PROTOTYPE || stmt->stmt.fn_prototype->name.len != 1) {
            continue;
        }
        const ast_stmt_fn_decl_t* proto = stmt->stmt.fn_prototype;
        const auto maybe_method
            = look_up_local_variable(method_scope, symbol_id(proto->name.start[0]));
        const auto maybe_func_did
            = maybe_method.empty()
                  ? OptId<DefId>{}
                  : try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_method.as_id()));
        if (maybe_func_did.empty() || !def(maybe_func_did.as_id()).holds<DefFunction>()) {
            continue;
        }
        const DefFunction& method = def(maybe_func_did.as_id()).as<DefFunction>();

        // the method's types in the prototype's order, a pack's share as a tuple, return last
        const IdSlice<TypeId> method_params = contract_param_types(maybe_func_did.as_id());
        llvm::SmallVector<TypeId> method_tids{};
        for (HirSize i = 0; i < method_params.len(); ++i) {
            method_tids.push_back(type_id(method_params.get(i)));
        }
        const size_t self_cnt = method.takes_self ? 1 : 0;
        const auto proto_params = llvm::ArrayRef(proto->params.start, proto->params.len);
        const bool proto_pack = !proto_params.empty() && proto_params.back()->pack;
        if (method_tids.size() < self_cnt + proto_params.size() - (proto_pack ? 1 : 0)) {
            continue;
        }
        llvm::SmallVector<OptId<TypeId>> tids_by_order{};
        for (size_t i = 0; i < proto->params.len; ++i) {
            if (!proto->params.start[i]->pack) {
                tids_by_order.emplace_back(method_tids[self_cnt + i]);
                continue;
            }
            llvm::SmallVector<TypeId> rest(method_tids.begin() + self_cnt + i, method_tids.end());
            tids_by_order.push_back(TypeResolver{*this, def_visitor}.make_anon_struct_type(rest));
        }
        tids_by_order.emplace_back(method.return_type.has_value()
                                       ? method.return_type.as_id()
                                       : type_for_builtin(builtin_type::voidd));

        llvm::SmallVector<DeductionStepId> steps{};
        for (auto it = gen_params.begin(); it != gen_params.end(); ++it) {
            const SymbolId sid = gen_param(it).name;
            auto maybe_step = proto->params.len ? recursive_deduction_step_helper_for_params(
                                                      DeductionStep{}, proto->params,
                                                      proto->params.start[0]->type, sid)
                                                : OptId<DeductionStepId>{};
            if (maybe_step.empty() && proto->return_type) {
                maybe_step = recursive_deduction_step_helper_for_params(
                    DeductionStep{.order_idx = static_cast<HirSize>(proto->params.len)},
                    ast_slice_of_params_t{}, proto->return_type, sid, true);
            }
            if (maybe_step.empty()) {
                break;
            }
            steps.push_back(maybe_step.as_id());
        }
        if (steps.size() != gen_params.len()) {
            continue;
        }
        const auto maybe_args = try_generic_args_from_deduction_guide(
            *this, def_visitor, deduction_guides.emplace_and_get_id(freeze_id_vec(steps)),
            tids_by_order);
        const auto maybe_instance
            = maybe_args.empty() ? OptId<DefId>{}
                                 : try_generic_instantiation(def_visitor, generic_contract_did,
                                                             maybe_args.as_id(), std::nullopt);
        if (maybe_instance.has_value()
            && def_visitor.type_has_or_gains_contract(self_tid, maybe_instance.as_id(), false)) {
            return maybe_args;
        }
    }
    return {};
}

/// returns nullptr if missed
static const ast_type_t* try_next_type(const ast_slice_of_stmts_t stmts, DeductionStep& step,
                                       bool skip = false) {
    if (skip) {
        ++step.order_idx;
    }
    step.depth = 0;
    step.sub_idx = 0;
    for (; step.order_idx < stmts.len; ++step.order_idx) {
        const ast_stmt_t* field = try_unravel_instance_fields(stmts.start[step.order_idx]);
        if (!field) {
            continue;
        }
        if (field->type == AST_STMT_VAR_DECL) {
            return field->stmt.var_decl.type;
        }
        return field->stmt.var_init_decl.type;
    }
    return nullptr;
}

[[nodiscard]] OptId<DeductionGuideId>
Context::try_deduction_guide_for_struct(const ast_stmt_struct_decl_t* stmt,
                                        IdSlice<GenericParamId> gen_params) {
    const ast_slice_of_stmts_t stmts = stmt->fields;

    if (!stmts.len) {
        return {};
    }

    llvm::SmallVector<DeductionStepId> deduction_steps;
    for (auto gen_param_idx = gen_params.begin(); gen_param_idx != gen_params.end();
         ++gen_param_idx) {
        SymbolId sid = this->gen_param(gen_param_idx).name;
        DeductionStep step{};
        const ast_type_t* ty = try_next_type(stmts, step);
        if (!ty) {
            return {};
        }
        const auto maybe_ded_step = recursive_deduction_step_helper_for_stmts(step, stmts, ty, sid);
        if (maybe_ded_step.empty()) {
            return {};
        }
        deduction_steps.push_back(maybe_ded_step.as_id());
    }

    return deduction_guides.emplace_and_get_id(freeze_id_vec(deduction_steps));
}

[[nodiscard]] OptId<DeductionStepId>
Context::recursive_deduction_step_helper_for_stmts(DeductionStep step, ast_slice_of_stmts_t stmts,
                                                   const ast_type_t* curr_type, SymbolId sid,
                                                   bool nested) {
    const auto nested_type = [this, &step, sid, &stmts] [[nodiscard]] (
                                 const ast_type_t* nested_type) -> OptId<DeductionStepId> {
        const OptId<DeductionStepId> maybe_nested = recursive_deduction_step_helper_for_stmts(
            DeductionStep{}, stmts, nested_type, sid, true); // nested = true
        if (maybe_nested.has_value()) {
            step.next = maybe_nested;
            return deduction_steps.emplace_and_get_id(step);
        }
        // nested was unsuccessful, so return none
        return {};
    };

    // tries to get the canonical_base
    const auto* canon_base_type = curr_type->canonical_base;
    const auto* curr = curr_type;
    while (curr != canon_base_type) {
        if (array_len_names(curr, sid)) {
            step.sub_idx = DeductionStep::ARRAY_LEN;
            return deduction_steps.emplace_and_get_id(step);
        }
        curr = type_try_inner(curr);
        if (!curr) {
            break;
        }
        ++step.depth;
    }

    switch (canon_base_type->tag) {
    case AST_TYPE_BASE: {
        const auto id_slice = canon_base_type->type.base.id;
        if (id_slice.len == 1 && symbol_id(id_slice.start[0]) == sid) {
            return deduction_steps.emplace_and_get_id(step);
        }
        break;
    }
    case AST_TYPE_GENERIC: {
        const auto gen_args = canon_base_type->type.generic.generic_args;

        for (size_t i = 0; i < gen_args.len; ++i) {
            const ast_generic_arg_t* arg = gen_args.start[i];

            // poison guard
            if (!arg->valid) {
                continue;
            }

            // try nested
            switch (arg->tag) {
            case AST_GENERIC_ARG_TYPE: {
                const auto maybe_nested = nested_type(arg->arg.type);
                if (maybe_nested.has_value()) {
                    return maybe_nested;
                }
                break;
            }
            case AST_GENERIC_ARG_EXPR: {
                if (arg->arg.expr->type == AST_EXPR_ID) {
                    const auto id_slice = arg->arg.expr->expr.id.slice;

                    if (id_slice.len != 1) {
                        break;
                    }
                    SymbolId base_sid = symbol_id(id_slice.start[0]);
                    // hit on this type
                    if (base_sid == sid) {
                        step.next = deduction_steps.emplace_and_get_id(DeductionStep{});
                        return deduction_steps.emplace_and_get_id(step);
                    }
                }
                break;
            }
            }

            // bump the sub-index as we go thru our subtypes within these generic args
            ++step.sub_idx;
        }
        break;
    }
    case AST_TYPE_FN_PTR: {
        if (canon_base_type->type.fn_ptr.return_type) {
            step.sub_idx = DeductionStep::RETURN_TYPE;
            const auto maybe_nested = nested_type(canon_base_type->type.fn_ptr.return_type);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            step.sub_idx = 0; // reset since return type failed
        }

        const ast_slice_of_types_t fn_params = canon_base_type->type.fn_ptr.param_types;
        for (size_t i = 0; i < fn_params.len; ++i) {
            step.pack = canon_base_type->type.fn_ptr.pack && i + 1 == fn_params.len;
            const auto maybe_nested = nested_type(fn_params.start[i]);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            ++step.sub_idx;
        }
        step.pack = false;
        break;
    }

    case AST_TYPE_ANON_STRUCT: {
        for (size_t i = 0; i < canon_base_type->type.anon_struct.types.len; ++i) {
            const ast_type_t* sub_type = canon_base_type->type.anon_struct.types.start[i];
            const auto maybe_nested = nested_type(sub_type);
            if (maybe_nested.has_value()) {
                return maybe_nested;
            }
            ++step.sub_idx;
        }
        break;
    }
    // not deducible through
    case AST_TYPE_STRUCT_APPLY_GENERIC:
        // these should never be canonical bases
    case AST_TYPE_REF_PTR:
    case AST_TYPE_ARR:
    case AST_TYPE_SLICE:
    case AST_TYPE_TYPEOF:
    case AST_TYPE_DECAY:
    case AST_TYPE_FN_PTR_PART:
    case AST_TYPE_STRUCT_AT:
    case AST_TYPE_INVALID:
        break;
    }

    // if we're not nested, try the next type
    if (!nested) {
        const auto* ty = try_next_type(stmts, step, true);
        if (!ty) {
            return {};
        }
        return recursive_deduction_step_helper_for_stmts(step, stmts, ty, sid);
    }
    return {};
}

CanonicalGenericArgsId Context::canonical_gen_args(GenericArgIdSliceId slice_id) {
    return canonical_compt_args_table.canonical(slice_id);
}

[[nodiscard]] OptId<DefId> Context::try_generic_instantiation(DefVisitor& def_visitor,
                                                              DefId orig_def_id,
                                                              GenericArgIdSliceId generic_args_id,
                                                              std::optional<Span> request_span) {
    // left off args take defaults
    if (const auto maybe_filled
        = try_with_default_gen_args(def_visitor, orig_def_id, gen_arg_id_slice(generic_args_id),
                                    span_for_gen_args(generic_args_id))) {
        generic_args_id = maybe_filled.as_id();
    }
    if (!validate_gen_args_for_def(def_visitor, orig_def_id, generic_args_id)) {
        return {};
    }
    generic_args_id = value_gen_args_as_param_types(orig_def_id, generic_args_id);

    const Def& def = this->def(def_visitor.visit_as_dependent(orig_def_id));
    CanonicalGenericArgsIdMapId map_id{};
    if (def.holds<DefGenericFunction>()) {
        map_id = def.as<DefGenericFunction>().generics_args_to_concrete_defs_map;
    } else if (def.holds<DefGenericStruct>()) {
        map_id = def.as<DefGenericStruct>().generics_args_to_concrete_defs_map;
    } else if (def.holds<DefGenericVariant>()) {
        map_id = def.as<DefGenericVariant>().generics_args_to_concrete_defs_map;
    } else if (def.holds<DefGenericContract>()) {
        map_id = def.as<DefGenericContract>().generics_args_to_concrete_defs_map;
    } else {
        return {};
    }
    InlineIdMap<CanonicalGenericArgsId, DefId>& map = this->generic_args_map(map_id);

    const auto canonical_args = canonical_gen_args(generic_args_id);

    const auto maybe_instance = map.at(canonical_args);

    // attempt new instatiation if there's not an existing one
    if (maybe_instance.empty()) {
        if (resol_state_of(orig_def_id) == Def::resol_state::attempting_insantiation) {
            def_visitor.visit_and_check_for_circular_instantiation(orig_def_id);
            return {}; // cyclical
        }
        const HirSize resolving_cnt
            = generic_def_to_resolving_cnt.at(outermost_generic_def(orig_def_id)).raw();
        const Span gen_args_span = span_for_gen_args(generic_args_id);
        const Span span
            = gen_args_span.is_generated() ? name_span_for_def(orig_def_id) : gen_args_span;
        if (resolving_cnt > MAX_GENERIC_INST_DEPTH) {
            report_generic_inst_limit(span);
            return {};
        }
        auto& inst_cnts = file_to_generic_inst_cnts.at(request_origin(span.file_id));
        const auto maybe_inst_cnt = inst_cnts.at(orig_def_id);
        const HirSize inst_cnt = maybe_inst_cnt.has_value() ? maybe_inst_cnt.as_id().raw() : 0;
        if (inst_cnt >= MAX_INSTS_PER_GENERIC_DEF) {
            emplace_diagnostic_with_message_value(span, diag_code::too_many_generic_instantiations,
                                                  diag_type::error,
                                                  DiagnosticSymbolAfterMessage{def.name});
            return {};
        }
        inst_cnts.insert(orig_def_id, CountId{inst_cnt + 1});
        const auto new_instance = make_new_generic_instantiation(
            def_visitor, orig_def_id, generic_args_id, map, request_span);

        if (new_instance.empty()) {
            return {};
        }
        return new_instance.as_id();
    }
    return maybe_instance.as_id();
}

[[nodiscard]] GenericArgIdSliceId
Context::value_gen_args_as_param_types(DefId did, GenericArgIdSliceId gen_args_id) {
    const auto maybe_params = try_generic_params_for_def(did);
    if (!maybe_params.has_value()) {
        return gen_args_id;
    }
    const IdSlice<GenericParamId> params = maybe_params.value();
    const IdSlice<GenericArgId> args = gen_arg_id_slice(gen_args_id);
    if (params.len() != args.len()) {
        return gen_args_id;
    }
    llvm::SmallVector<GenericArgId> converted{};
    bool changed = false;
    for (HirSize i = 0; i < args.len(); ++i) {
        const GenericArgId aid = gen_arg_id(args.get(i));
        converted.push_back(aid);
        const GenericParam& param = gen_param(gen_param_id(params.get(i)));
        const GenericArg arg = gen_arg(aid);
        if (!param.holds<GenericParamVariable>() || !arg.holds<ExecId>()) {
            continue;
        }
        const Exec& e = exec(arg.as<ExecId>());
        const Type& param_ty = type(try_decay(param.as<GenericParamVariable>().type));
        if (!e.holds<ExecConst>() || !param_ty.holds<TypeBuiltin>()) {
            continue;
        }
        const ExecConst c = e.as<ExecConst>();
        const std::optional<ExecConst> maybe_cast
            = c.try_cast_to(*this, param_ty.as<TypeBuiltin>().type);
        if (!maybe_cast.has_value() || maybe_cast->type_builtin() == c.type_builtin()) {
            continue;
        }
        converted.back() = emplace_generic_arg(emplace_compt_exec(maybe_cast.value(), e.span));
        changed = true;
    }
    if (!changed) {
        return gen_args_id;
    }
    return emplace_generic_arg_id_slice(freeze_id_vec(converted));
}

[[nodiscard]] std::optional<IdSlice<GenericParamId>>
Context::try_generic_params_for_def(DefId did) const {
    const Def& def = this->def(did);
    if (def.holds<DefGenericStruct>()) {
        return def.as<DefGenericStruct>().generic_params;
    }
    if (def.holds<DefGenericFunction>()) {
        return def.as<DefGenericFunction>().generic_params;
    }
    if (def.holds<DefGenericVariant>()) {
        return def.as<DefGenericVariant>().generic_params;
    }
    if (def.holds<DefGenericContract>()) {
        return def.as<DefGenericContract>().generic_params;
    }

    return {};
}

[[nodiscard]] std::optional<IdSlice<GenericParamId>>
Context::try_generic_params_for_instance_def(DefId did) const {
    if (const auto maybe_original = original_generic_def(did)) {
        return try_generic_params_for_def(maybe_original.as_id());
    }
    const OptId<DefId> parent = def(did).parent;
    return parent.has_value() ? try_generic_params_for_instance_def(parent.as_id()) : std::nullopt;
}

[[nodiscard]] OptId<DefId> Context::try_generic_parent_for_def(DefId did) const {
    const Def* curr_def = &def(did);
    while (true) {
        auto maybe_generic_args = generic_args_for_def(did);
        if (maybe_generic_args.has_value()) {
            return did;
        }
        if (curr_def->parent.empty()) {
            return {};
        }
        did = curr_def->parent.as_id();
        curr_def = &def(did);
    }
    return {};
}

[[nodiscard]] HirSize Context::try_num_generic_params_for_def(DefId did) const {
    const ast_stmt_t* st = def_ast_node(did);
    switch (st->type) {
    case AST_STMT_STRUCT_DEF: {
        return st->stmt.struct_decl.generic_params.len;
    }
    case AST_STMT_VARIANT_DEF:
        return st->stmt.variant_decl.generic_params.len;
    case AST_STMT_FN_DECL:
        return st->stmt.fn_decl->generic_params.len;
    case AST_STMT_CONTRACT_DEF:
        return st->stmt.contract_decl.generic_params.len;
    default:
        break;
    }
    return 0;
}

[[nodiscard]] InlineIdMap<CanonicalGenericArgsId, ExecId>&
Context::compt_args_map(CanonicalComptArgsIdMapId map_id) {
    return canonical_compt_args_id_to_exec_id_map.at(map_id);
}

[[nodiscard]] CanonicalComptArgsIdMapId Context::make_compt_args_map() {
    return canonical_compt_args_id_to_exec_id_map.emplace_and_get_id(compt_args_arena);
}

std::optional<Span> Context::request_span_from_gen_args(DefId generic_did,
                                                        GenericArgIdSliceId gen_args_id) {
    std::optional<Span> maybe_decl_span{};
    if (const ast_stmt_t* node = def_ast_node(generic_did)) {
        maybe_decl_span = Span{*this, def(generic_did).span.file_id, node->first, node->last};
    }
    std::optional<Span> maybe_span{};
    const auto gen_args = gen_arg_id_slice(gen_args_id);
    for (auto idx = gen_args.begin(); idx != gen_args.end(); ++idx) {
        const Span arg_span = gen_arg(gen_arg_id(idx))
                                  .visit(Ovld{
                                      [&](ExecId eid) { return exec(eid).span; },
                                      [&](TypeId tid) { return type(tid).span; },
                                  });
        if (arg_span.is_generated()
            || (maybe_decl_span.has_value() && arg_span.contained_in(maybe_decl_span.value()))) {
            continue;
        }
        if (!maybe_span.has_value()) {
            maybe_span = arg_span;
        } else if (arg_span.file_id == maybe_span->file_id && arg_span.start >= maybe_span->start) {
            maybe_span = Span::combine(maybe_span.value(), arg_span);
        }
    }
    return maybe_span;
}

Span Context::span_for_gen_args(GenericArgIdSliceId gen_arg_slice) const {
    auto span = [this](GenericArgId gid) {
        Ovld vs{
            [this](ExecId eid) { return exec(eid).span; },
            [this](TypeId tid) { return type(tid).span; },
        };
        return this->gen_arg(gid).visit(vs);
    };

    const auto slice = gen_arg_id_slice(gen_arg_slice);

    const Span span1 = span(gen_arg_id(slice.begin()));

    const Span span2 = span(gen_arg_id(slice.last_elem()));

    return Span::combine(span1, span2);
}

void Context::record_function_def(DefId def_id) { all_function_dids.push_back(def_id); }

void Context::record_static_var_def(DefId def_id) { all_static_var_dids.push_back(def_id); }

void Context::record_static_struct_member_def(DefId def_id) {
    static_struct_member_dids.push_back(def_id);
}

void Context::register_gen_args_for_def(DefId did, GenericArgIdSliceId gen_args_id) {
    def_to_gen_args.insert(did, gen_args_id);
}

OptId<GenericArgIdSliceId> Context::try_gen_args_for_def(DefId did) const {
    return def_to_gen_args.at(did);
}

[[nodiscard]] OptId<GenericArgIdSliceId> Context::search_for_gen_args_for_def(DefId did) const {
    const auto maybe_args = try_gen_args_for_def(did);
    if (maybe_args.has_value()) {
        return maybe_args;
    }

    const Def& d = def(did);
    if (d.parent.has_value()) {
        return search_for_gen_args_for_def(d.parent.as_id());
    }
    return {};
}

[[nodiscard]] bool
Context::def_or_recursive_parent_of_def_is_unspecialized_generic(DefId did) const {
    const Def& d = def(did);
    // positive base case: current def is generic itself
    if (d.generic) {
        return true;
    }
    if (d.parent.empty()) {
        // negative base case: current def is not generic nor has parent
        return false;
    }

    // try recurse
    return def_or_recursive_parent_of_def_is_unspecialized_generic(d.parent.as_id());
}

bool Context::def_has_unspecialed_generic_parent(DefId did) const {
    const Def& d = def(did);

    // no parent so of course no
    if (d.parent.empty()) {
        return false;
    }

    // just recurse on parent with this algo
    return def_or_recursive_parent_of_def_is_unspecialized_generic(d.parent.as_id());
}

void Context::insert_gen_arg_into_scope(const GenericParam& param, GenericArg arg, DefId parent,
                                        ScopeId scope) {
    Ovld vs{[&, this](GenericParamType) {
                if (arg.holds<TypeId>()) {
                    register_generated_deftype(scope, param.name, arg.as<TypeId>(), parent,
                                               type(arg.as<TypeId>()).span);
                }
            },
            [&, this](GenericParamVariable v) {
                if (arg.holds<ExecId>()) {
                    const auto maybe_from_tid = infer_type_from_exec(arg.as<ExecId>());
                    OptId<ExecId> maybe_conv_eid{};
                    if (maybe_from_tid.has_value()
                        && !type_inferable_as(maybe_from_tid.as_id(), v.type)) {
                        maybe_conv_eid = try_convert_to(arg.as<ExecId>(), v.type);
                    }
                    const auto p = register_compt_def(
                        param.name, exec(arg.as<ExecId>()).span, parent,
                        DefVariable{.type_id = TypeTransformer<TypeContainsVar>{*this}(v.type)
                                                       && maybe_from_tid
                                                   ? maybe_from_tid.as_id()
                                                   : v.type,
                                    .compt_value
                                    = maybe_conv_eid ? maybe_conv_eid.as_id() : arg.as<ExecId>()});
                    insert_variable(scope, param.name, p);
                }
            }};
    param.visit(vs);
}

void Context::insert_gen_args_into_scope(DefId orginal_generic_did, DefId instance_did,
                                         ScopeId scope, GenericArgIdSliceId gen_args_id) {
    const auto maybe_gen_params = try_generic_params_for_def(orginal_generic_did);
    if (!maybe_gen_params.has_value()) {
        return;
    }
    const auto param_slice = maybe_gen_params.value();
    const auto args_slice = gen_arg_id_slice(gen_args_id);
    for (HirSize i = 0; i < param_slice.len(); ++i) {
        insert_gen_arg_into_scope(gen_param(param_slice.get(i)), gen_arg(args_slice.get(i)),
                                  instance_did, scope);
    }
}

[[nodiscard]] bool Context::validate_gen_args_for_def(DefVisitor& def_visitor, DefId did,
                                                      GenericArgIdSliceId gen_args_id) {
    if (!def(did).generic) {
        const Def& d = def(did);
        auto d0 = emplace_diagnostic(
            span_for_gen_args(gen_args_id), diag_code::is_not_generic, diag_type::error,
            DiagnosticSymbolBeforeMessage{.sid = d.name},
            DiagnosticSubCode{.sub_code = diag_code::does_not_take_generic_arguments});
        auto d1 = emplace_diagnostic_with_message_value(
            d.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = d.name});
        link_diagnostic(d0, d1);
        return false;
    }

    def_visitor.visit_as_dependent(did);
    const auto maybe_gen_params = try_generic_params_for_def(did);
    if (!maybe_gen_params.has_value()) {
        return false; // this shouldn't happen, but we need to return false here to protect
                      // invariance
    }
    const auto param_slice = maybe_gen_params.value();

    const IdSlice<GenericArgId> arg_slice = gen_arg_id_slice(gen_args_id);

    if (param_slice.len() != arg_slice.len()) {
        Span span = span_for_gen_args(gen_args_id);
        const auto d0 = emplace_diagnostic_with_message_value(
            span, diag_code::only_message_value_is_meaningful, diag_type::error,
            DiagnosticGenArgsExpectedButGotNumArgs{
                .name = def(did).name,
                .expected_sid = symbol_id(std::to_string(param_slice.len())),
                .got_sid = symbol_id(std::to_string(arg_slice.len()))});
        const auto d1 = emplace_diagnostic_with_message_value(
            def(did).span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def(did).name});
        link_diagnostic(d0, d1);
        return {};
    }

    DiagLinker dl{*this};
    llvm::SmallVector<std::pair<TypeId, DefId>> unmet_contracts{};
    auto validate_arg = [&, this](GenericArgId aid, GenericParamId pid) -> bool {
        Ovld vs{
            [&, this, pid](TypeId tid) -> bool {
                GenericParam param = gen_param(pid);
                if (param.holds<GenericParamVariable>()) {
                    dl.link(emplace_diagnostic(
                        type(tid).span, diag_code::gen_arg_expected_a_value_expression_not_a_type,
                        diag_type::error));
                    dl.link(emplace_diagnostic_with_message_value(
                        type(tid).span, diag_code::should_a_compt_value_of_type, diag_type::note,
                        DiagnosticTypeAfterMessage{.tid = param.as<GenericParamVariable>().type}));
                    dl.link(emplace_diagnostic_with_message_value(
                        param.span, diag_code::declared_here, diag_type::note,
                        DiagnosticSymbolBeforeMessage{.sid = param.name}));
                    return false;
                }
                if (param.holds<GenericParamType>()) {
                    const auto contracts = param.as<GenericParamType>().contracts;
                    bool cooked = false;
                    for (auto didx = contracts.begin(); didx != contracts.end(); ++didx) {
                        DefId contract_did = def_id(didx);
                        if (!def_visitor.type_has_or_gains_contract(
                                tid, def_visitor.visit_as_dependent(contract_did), false)) {
                            dl.link(emplace_diagnostic_with_message_value(
                                type(tid).span, diag_code::does_not_have_contract, diag_type::error,
                                DiagnosticTypeBeforeMessageAndContractAfter{
                                    .tid = tid, .contract_did = contract_did}));
                            unmet_contracts.emplace_back(tid, contract_did);
                            cooked = true;
                        }
                    }
                    if (cooked) {
                        dl.link(emplace_diagnostic_with_message_value(
                            param.span, diag_code::declared_here_as_constrained_generic_parameter,
                            diag_type::note, DiagnosticSymbolBeforeMessage{.sid = param.name}));
                        if (const auto maybe_did = try_def_id_for_type_id(tid);
                            maybe_did.has_value()) {
                            const Def& d = def(maybe_did.as_id());
                            dl.link(emplace_diagnostic_with_message_value(
                                name_span_for_def(maybe_did.as_id()),
                                diag_code::declared_here_without_necessary_contracts,
                                diag_type::note, DiagnosticSymbolBeforeMessage{.sid = d.name}));
                        }
                    }
                    return !cooked;
                }
                return false; // fallback (unreachable)
            },
            [this, pid, &dl](ExecId eid) -> bool {
                GenericParam param = gen_param(pid);
                if (param.holds<GenericParamVariable>()) {
                    OptId<TypeId> maybe_tid = infer_type_from_exec(eid);

                    const auto expected_tid = param.as<GenericParamVariable>().type;

                    if (maybe_tid.empty()) {
                        dl.link(emplace_diagnostic_with_message_value(
                            exec(eid).span, diag_code::generic_argument_expected_value_of_type,
                            diag_type::error, DiagnosticTypeAfterMessage{.tid = expected_tid}));
                        dl.link(emplace_diagnostic_with_message_value(
                            param.span, diag_code::declared_here, diag_type::note,
                            DiagnosticSymbolBeforeMessage{.sid = param.name}));
                        return false;
                    }
                    if (!type_inferable_as(maybe_tid.as_id(), expected_tid)
                        && !is_convertible_to(eid, expected_tid)) {
                        dl.link(emplace_diagnostic_with_message_value(
                            exec(eid).span, diag_code::generic_argument_expected_value_of_type,
                            diag_type::error,
                            DiagnosticTyButGot{.expected_tid = expected_tid,
                                               .got_tid = maybe_tid.as_id()}));
                        dl.link(emplace_diagnostic_with_message_value(
                            param.span, diag_code::declared_here, diag_type::note,
                            DiagnosticSymbolBeforeMessage{.sid = param.name}));

                        return false;
                    }
                    return true;
                }
                if (param.holds<GenericParamType>()) {
                    dl.link(emplace_diagnostic(
                        exec(eid).span, diag_code::gen_arg_expected_a_type_not_a_value_expression,
                        diag_type::error));
                    dl.link(emplace_diagnostic_with_message_value(
                        param.span, diag_code::declared_here, diag_type::note,
                        DiagnosticSymbolBeforeMessage{.sid = param.name}));

                    return false;
                }
                return false; // fallback (unreachable)
            }};
        return gen_arg(aid).visit(vs);
    };

    bool cooked = false;
    for (HirSize i = 0; i < arg_slice.len(); ++i) {
        cooked |= !validate_arg(gen_arg_id(arg_slice.get(i)), gen_param_id(param_slice.get(i)));
    }
    if (cooked) {
        dl.link(emplace_diagnostic_with_message_value(
            def(did).span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = def(did).name}));
    }
    // explain why only once the chain above is complete, so that the error at the use comes first
    for (const auto& [tid, contract_did] : unmet_contracts) {
        (void)def_visitor.type_has_or_gains_contract(tid, contract_did, true);
    }
    return !cooked;
}

[[nodiscard]] OptId<DefId> Context::try_instantiate_def_on_scoped_lookup_if_needed(
    DefVisitor& def_visitor, TickableGenArgSlice& targs, DefId orig_did, bool last,
    OptId<GenericArgIdSliceId>* maybe_partial_out) {
    const Def& orig_def = def(def_visitor.visit_as_dependent(orig_did));
    const IdSlice<GenericArgId> remaining_args = targs.remaining();
    if (!orig_def.generic) {
        const Def& d = def(orig_did);
        if (last && remaining_args.len() > 0) {
            auto d0 = emplace_diagnostic_with_message_value(
                span_for_gen_args(emplace_generic_arg_id_slice(remaining_args)),
                diag_code::does_not_take_generic_arguments, diag_type::error,
                DiagnosticSymbolBeforeMessage{.sid = d.name});
            auto d1 = emplace_diagnostic_with_message_value(
                d.span, diag_code::declared_here, diag_type::note,
                DiagnosticSymbolBeforeMessage{.sid = d.name});
            link_diagnostic(d0, d1);
        }
        return orig_did;
    }

    if (last && maybe_partial_out && orig_def.holds<DefGenericFunction>()
        && remaining_args.len() < try_num_generic_params_for_def(orig_did)) {
        if (!remaining_args.is_empty()) {
            *maybe_partial_out = emplace_generic_arg_id_slice(remaining_args);
        }
        return orig_did;
    }

    const HirSize num_params = try_num_generic_params_for_def(orig_did);
    if (!num_params) {
        return {};
    }
    const std::optional<IdSlice<GenericArgId>> maybe_gen_args = targs.tick(num_params);
    if (!maybe_gen_args.has_value() || maybe_gen_args.value().is_empty()) {
        GenericArg arg = gen_arg(targs.curr_arg());
        const Def& d = def(orig_did);
        Span span = arg.holds<ExecId>() ? exec(arg.as<ExecId>()).span : type(arg.as<TypeId>()).span;
        // earlier defs took every arg, so this one takes all defaults
        if (const auto maybe_inst = try_all_defaults_instance(def_visitor, orig_did, span)) {
            return maybe_inst.value();
        }
        auto d0 = emplace_diagnostic_with_message_value(
            span, diag_code::no_generic_args_provided_for, diag_type::error,
            DiagnosticSymbolAfterMessage{.sid = d.name});
        auto d1 = emplace_diagnostic_with_message_value(
            d.span, diag_code::declared_here, diag_type::note,
            DiagnosticSymbolBeforeMessage{.sid = d.name});
        link_diagnostic(d0, d1);
        return {};
    }
    // if last, consume remaining args, else used the ticked args
    return try_generic_instantiation(
        def_visitor, orig_did,
        emplace_generic_arg_id_slice(last ? remaining_args : maybe_gen_args.value()));
}

OptId<TypeId> Context::infer_type_from_exec(ExecId eid) {
    // use a poison value to indicate the we did indeed check this but couldn't get a TypeId
    // (very rare but possible), we must do this since the map function foo.at() already returns
    // an optional id, so we need an extra value besides none to indicate this
    static constexpr TypeId POISONED{HIR_SIZE_MAX};

    const HirSize idx = eid.raw();
    const auto maybe_existing
        = idx < exec_to_type_id.size() ? exec_to_type_id[idx] : OptId<TypeId>{};

    if (maybe_existing.has_value()) {
        if (maybe_existing.as_id() == POISONED) {
            return {};
        }
        return maybe_existing;
    }

    const auto maybe_new = do_type_inference_from_exec(eid);

    if (idx >= exec_to_type_id.size()) {
        exec_to_type_id.resize(std::max<size_t>(execs.size() + 1, idx + 1));
    }
    exec_to_type_id[idx] = maybe_new.has_value() ? maybe_new.as_id() : POISONED;

    return maybe_new;
}

[[nodiscard]] bool Context::is_convertible_to(ExecId eid, TypeId into_tid) {
    // TODO: for now this has to be kept in sync with Context::try_convert_to, which is bad, try
    // to factor out into a template upon next change

    const Exec& ex = this->exec(eid);

    // since lengthless exec can't be inferred
    if (ex.holds<ExecListLiteral>() && !ex.as<ExecListLiteral>().len()) {
        const auto& ty = type(into_tid);
        if (ty.template holds<TypeSlice>()) {
            return true;
        }
        return {};
    }

    // make sure all list literals can be assigned to compt slices
    if (ex.is_list() && type(into_tid).template holds<TypeSlice>() && ex.list_elem_tid().has_value()
        && type_inferable_as(type(into_tid).template as<TypeSlice>().inner,
                             ex.list_elem_tid().as_id())) {
        return true;
    }

    OptId<TypeId> maybe_inferred_etid = infer_type_from_exec(eid);
    if (maybe_inferred_etid.has_value()
        && type_inferable_as(maybe_inferred_etid.as_id(), into_tid)) {
        return true;
    }

    if (!ex.holds<ExecConst>()) {
        return {};
    }
    const Type& ty = type(into_tid);
    if (!ty.holds<TypeBuiltin>()) {
        return {};
    }
    auto conv = ex.as<ExecConst>().try_safe_convert_to(ty.as<TypeBuiltin>().type);
    if (!conv.has_value()) {
        return {};
    }
    return true;
}

[[nodiscard]] OptId<ExecId> Context::try_convert_to(ExecId eid, TypeId into_tid) {

    // TODO: for now this has to be kept in sync with Context::is_convertible_to, which is bad,
    // try to factor out into a template upon next change

    // re-emplacing here so that infer_type_from_exec can newly cache the updated val

    const Exec& ex = this->exec(eid);

    // since lengthless exec can't be inferred
    if (ex.holds<ExecListLiteral>() && !ex.as<ExecListLiteral>().len()) {
        const auto& ty = type(into_tid);
        if (ty.template holds<TypeSlice>()) {
            return emplace_exec(ex.value, ex.span, ex.compt);
        }
        return {};
    }

    // make sure all list literals can be assigned to compt slices
    if (ex.is_list() && type(into_tid).template holds<TypeSlice>() && ex.list_elem_tid().has_value()
        && type_inferable_as(type(into_tid).template as<TypeSlice>().inner,
                             ex.list_elem_tid().as_id())) {
        return emplace_exec(ex.value, ex.span, ex.compt);
    }

    OptId<TypeId> maybe_inferred_etid = infer_type_from_exec(eid);
    if (maybe_inferred_etid.has_value()
        && type_inferable_as(maybe_inferred_etid.as_id(), into_tid)) {
        return emplace_exec(ex.value, ex.span, ex.compt);
    }

    if (!ex.holds<ExecConst>()) {
        return {};
    }
    const Type& ty = type(into_tid);
    if (!ty.holds<TypeBuiltin>()) {
        return {};
    }
    auto conv = ex.as<ExecConst>().try_safe_convert_to(ty.as<TypeBuiltin>().type);
    if (!conv.has_value()) {
        return {};
    }
    return emplace_exec(ExecConst{conv.value()}, ex.span, ex.compt);
}

OptId<TypeId> Context::do_type_inference_from_exec(ExecId eid) {
    const Exec& exec = this->exec(eid);

    auto vs = Ovld{
        [this](const ExecUnionInit& d) -> OptId<TypeId> {
            return emplace_type(TypeUnion{.def_id = d.union_def_id}, Span::generated(), false);
        },
        [this](const ExecVariantInit& d) -> OptId<TypeId> {
            const auto did = d.variant_def_id;
            const auto variant_def = def(did);

            if (!variant_def.template holds<DefVariant>()) {
                return {};
            }

            const auto maybe_gen_args = variant_def.template as<DefVariant>().maybe_generic_args;

            return emplace_type(TypeVariant{.def_id = did,
                                            .gen_args_slice = maybe_gen_args,
                                            .generic = maybe_gen_args.has_value()},

                                Span::generated(), false);
        },
        [this](const ExecStructInit& d) -> OptId<TypeId> {
            auto struct_did = d.struct_def_id;

            const auto struct_def = def(struct_did);

            if (!struct_def.template holds<DefStruct>()) {
                return {};
            }

            const auto maybe_gen_args = struct_def.template as<DefStruct>().maybe_generic_args;

            return emplace_type(
                TypeStruct{
                    .def_id = struct_did,
                    .gen_args_slice = maybe_gen_args,
                    .anonymous = d.anonymous,
                },
                Span::generated(), false);
        },
        [](const ExecVariable& d) -> OptId<TypeId> { return d.type_id; },
        [](const ExecFnPtr& d) -> OptId<TypeId> { return d.fn_ptr_tid; },
        [this](const ExecComptConstant& d) -> OptId<TypeId> {
            auto bin_type = d.type_builtin();
            return type_for_builtin(bin_type);
        },
        [this, &exec](const ExecListLiteral& d) -> OptId<TypeId> {
            auto maybe_contained_type = d.elem_type_id;
            if (maybe_contained_type.empty()) {
                emplace_diagnostic(exec.span, diag_code::cannot_infer_type_of_expression_at_compt,
                                   diag_type::error);
                return {};
            }
            auto contained_type = maybe_contained_type.as_id();
            auto len = d.len();
            return emplace_type(
                TypeArr{
                    .inner = contained_type,
                    .compt_size_expr = std::nullopt,
                    .canonical_size = len,
                },
                Span::generated(), false);
        },
        [this](const ExecArrayInit& d) -> OptId<TypeId> {
            return emplace_type(TypeArr{.inner = d.elem_type_id,
                                        .compt_size_expr = std::nullopt,
                                        .canonical_size = d.len},
                                Span::generated(), false);
        },
        [this](const ExecRange& d) -> OptId<TypeId> {
            DefVisitor def_visitor{*this};
            const auto maybe_start_tid = infer_type_from_exec(d.start);
            if (maybe_start_tid.empty()) {
                return {};
            }
            const auto maybe_decayed_tid
                = TypeResolver{*this, def_visitor}.decay_type(maybe_start_tid.as_id());
            if (maybe_decayed_tid.empty()) {
                return {};
            }
            const GenericArgIdSliceId gargs
                = emplace_generic_arg_id_slice(freeze_id_vec(llvm::SmallVector<GenericArgId, 1>{
                    emplace_generic_arg(maybe_decayed_tid.as_id())}));

            const OptId<DefId> range_def_id
                = look_up_scoped_type_generic(def_visitor, root_scope(),
                                              freeze_id_vec(llvm::SmallVector<SymbolId, 2>{
                                                  symbol_id<"std">(), symbol_id<"Range">()}),
                                              Span::generated(), gargs);

            if (range_def_id.has_value()) {
                return emplace_type(
                    TypeStruct{
                        .def_id = range_def_id.as_id(),
                        .gen_args_slice = gargs,
                    },
                    Span::generated(), false);
            }
            return {};
        },
        [this](const ExecAssignment& d) -> OptId<TypeId> { return infer_type_from_exec(d.lhs); },
        [this](const ExecMemberAccess& d) -> OptId<TypeId> {
            const auto maybe_owner_tid = infer_type_from_exec(d.owner);
            if (maybe_owner_tid.empty()) {
                return {};
            }
            const bool owner_mut = type(maybe_owner_tid.as_id()).mut;
            const TypeId member_tid = def(d.member).as<DefVariable>().type_id;
            const Type& member_ty = type(member_tid);
            if (member_ty.mut == owner_mut) {
                return member_tid;
            }
            return emplace_type(member_ty.value, member_ty.span, owner_mut);
        },
        [this](const ExecBinary& d) -> OptId<TypeId> {
            switch (d.op) {
            case binary_op::greater_than:
            case binary_op::less_than:
            case binary_op::greater_than_or_equal:
            case binary_op::less_than_or_equal:
            case binary_op::bool_equal:
            case binary_op::bool_not_equal:
            case binary_op::bool_or:
            case binary_op::bool_and:
                return type_for_builtin(builtin_type::boolean);
            default:
                break;
            }
            const auto maybe_lhs_tid = infer_type_from_exec(d.lhs);
            if (maybe_lhs_tid.empty()) {
                return {};
            }
            const Type& lhs_ty = type(maybe_lhs_tid.as_id());
            if (!lhs_ty.mut) {
                return maybe_lhs_tid;
            }
            return emplace_type(lhs_ty.value, lhs_ty.span, false);
        },
        [](const ExecCast& d) -> OptId<TypeId> { return d.target_tid; },
        [this](const ExecSubscript& d) -> OptId<TypeId> {
            const auto maybe_tid = infer_type_from_exec(d.base);
            if (maybe_tid.empty()) {
                return {};
            }
            // since the ExecSubscript is already type checked, we know LHS must either be a
            // ptr, an array, a slice, or a str
            const Type& base_ty = type(maybe_tid.as_id());
            // str data is never mutable thru subscripting
            if (base_ty.holds<TypeBuiltin>()
                && base_ty.as<TypeBuiltin>().type == builtin_type::str) {
                return type_for_builtin(builtin_type::u8);
            }
            // element mutability lives on the inner type (top level mut is only rebindability)
            return base_ty.try_inner().as_id();
        },
        [](const ExecSlice& d) -> OptId<TypeId> { return d.slice_tid; },
        [this](const ExecFnCall& d) -> OptId<TypeId> {
            const auto maybe_tid = infer_type_from_exec(d.callee);
            if (maybe_tid.empty()) {
                return {};
            }
            const Type& ty = type(maybe_tid.as_id());
            // only return return_type if it has a value since empty communicate poisoned. no
            // return type should be considered `void` in the type system
            if (ty.holds<TypeFnPtr>() && ty.as<TypeFnPtr>().return_type.has_value()) {
                return ty.as<TypeFnPtr>().return_type;
            }
            return type_for_builtin(builtin_type::voidd);
        },
        [this](const ExecBorrow& d) -> OptId<TypeId> {
            const auto maybe_inner_tid = infer_type_from_exec(d.borrowee);
            if (maybe_inner_tid.empty()) {
                return {};
            }
            // borrowing a ref is still just a ref
            if (type(maybe_inner_tid.as_id()).holds<TypeRef>()) {
                return maybe_inner_tid;
            }
            return emplace_ref(maybe_inner_tid.as_id(), d.mut, Span::generated());
        },
        [this](const ExecAddrOf& d) -> OptId<TypeId> {
            const auto maybe_inner = infer_type_from_exec(d.addressed);
            if (maybe_inner.empty()) {
                return {};
            }
            // like & and &mut, only ^mut makes the pointee mut
            return emplace_type(TypePtr{.inner = with_mut(maybe_inner.as_id(), d.mut)},
                                Span::generated(), false);
        },
        [this](const ExecDeref& d) -> OptId<TypeId> {
            const auto maybe_tid = infer_type_from_exec(d.dereferenced);
            if (maybe_tid.empty()) {
                return {};
            }
            if (type(maybe_tid.as_id()).holds<TypeRef>()) {
                return with_mut(type(maybe_tid.as_id()).as<TypeRef>().inner, d.mut);
            }
            // fine since maybe_tid should be a ref/ptr type which has an inner
            const auto inner_tid = type(maybe_tid.as_id()).try_inner().as_id();
            const Type& ty = type(inner_tid);
            if (!ty.mut && d.mut) {
                return emplace_type(ty.value, ty.span, true);
            }
            return inner_tid;
        },
        [this](const ExecCompoundAssignment& d) -> OptId<TypeId> {
            return infer_type_from_exec(d.lhs);
        },
        [this](const ExecUnary& d) -> OptId<TypeId> {
            if (d.op == unary_op::bool_not) {
                return type_for_builtin(builtin_type::boolean);
            }
            return infer_type_from_exec(d.operand);
        },
        [this](const ExecBuiltinAccess& d) -> OptId<TypeId> {
            switch (d.kind) {
            case builtin_access::range_start:
            case builtin_access::range_end: {
                const Exec& e = this->exec(d.from);
                if (!e.holds<ExecRange>()) {
                    return {};
                }
                return infer_type_from_exec(e.as<ExecRange>().start);
            }
            case builtin_access::str_len:
            case builtin_access::slice_len:
                return usize_type();
            case builtin_access::str_ptr: {
                return emplace_type(TypePtr{.inner = type_for_builtin(builtin_type::u8)},
                                    Span::generated(), false);
            }
            case builtin_access::slice_ptr: {
                const auto maybe_from_tid = infer_type_from_exec(d.from);
                if (maybe_from_tid.empty()) {
                    return {};
                }
                const auto maybe_inner_tid = type(maybe_from_tid.as_id()).try_inner();
                if (maybe_inner_tid.empty()) {
                    return {};
                }
                return emplace_type(TypePtr{.inner = maybe_inner_tid.as_id()}, Span::generated(),
                                    false);
            }
            case builtin_access::variant_discriminant: {
                const auto maybe_from_tid = infer_type_from_exec(d.from);
                if (maybe_from_tid.empty()) {
                    return {};
                }
                const Type& from_ty = type(maybe_from_tid.as_id());
                if (!from_ty.holds<TypeVariant>()) {
                    return {};
                }
                const auto& variant = def(from_ty.as<TypeVariant>().def_id).as<DefVariant>();
                return type_for_builtin(variant.type_of_discriminant());
            }
            }
            return {};
        },
        // these are ctrl and do not yield values
        [](const ExecMatch& d) -> OptId<TypeId> { return d.result_tid; },
        [](const ExecMatchBranch&) -> OptId<TypeId> { return {}; },
        [](const ExecTernaryIf& d) -> OptId<TypeId> { return d.result_tid; },
        [this](const ExecMove& d) -> OptId<TypeId> { return infer_type_from_exec(d.exec); },
        [](const ExecVariantFieldInit&) -> OptId<TypeId> { return {}; },
        [](const ExecBlock&) -> OptId<TypeId> { return {}; },
        [](const ExecBranch&) -> OptId<TypeId> { return {}; },
        [](const ExecReturn&) -> OptId<TypeId> { return {}; },
        [](const ExecYield&) -> OptId<TypeId> { return {}; },
        [this](const ExecPanic& d) -> OptId<TypeId> {
            return d.result_tid.has_value() ? d.result_tid : type_for_builtin(builtin_type::voidd);
        },
        [](const ExecJump&) -> OptId<TypeId> { return {}; },
        [](const ExecLoop&) -> OptId<TypeId> { return {}; },
    };

    return exec.visit(vs);
}

[[nodiscard]] OptId<OffsetSliceId> Context::offset_slice_for_type(TypeId tid) {
    const auto& ty = type(tid);

    // we do this because every anonymous struct has it's own definition but similar ones share
    // a canonical type
    const auto maybe_existing = canon_tid_to_offset_slice.at(ty.canonical);

    if (maybe_existing.has_value()) {
        return maybe_existing;
    }

    OptId<OffsetSliceId> maybe_new{};

    if (ty.holds<TypeStruct>()) {
        maybe_new = def_id_to_offset_slice.at(ty.as<TypeStruct>().def_id);
        if (maybe_new.empty()) {
            // this calculate the layout (and sets offset)
            const auto _ = layout_for_type(tid);
            maybe_new = def_id_to_offset_slice.at(ty.as<TypeStruct>().def_id);
        }
    } else if (ty.holds<TypeVariant>()) {
        maybe_new = def_id_to_offset_slice.at(ty.as<TypeVariant>().def_id);
        // this calculate the layout (and sets offset)
        if (maybe_new.empty()) {
            const auto _ = layout_for_type(tid);
            maybe_new = def_id_to_offset_slice.at(ty.as<TypeVariant>().def_id);
        }
    }

    // cache for the canonical type
    if (maybe_new.has_value()) {
        canon_tid_to_offset_slice.insert(ty.canonical, maybe_new.as_id());
    }

    return maybe_new;
}

[[nodiscard]] const llvm::SmallVectorImpl<hir::DiagnosticId>&
Context::diagnostics_for_file(hir::FileId fid) const {
    return this->file_to_diagnostics.at(fid);
}
[[nodiscard]] const compiler_error_list_t&
Context::parser_diagnostics_for_file(hir::FileId fid) const {
    return ast(fid).error_list();
}

std::string Context::message_for_parser_diagnostic(const compiler_error_t& err) {
    std::string str;
    str += error_message_for_code(err.error_code);
    str += ' ';
    const char* const context = error_message_context_for(&err);
    if (strlen(context)) {
        str += '`';
        str += context;
        str += '`';
    }
    return str;
}

std::string Context::pretty_preview_for_def(DefId did, string_preview_mode preview_mode) {
    return def_to_pretty_string_preview(*this, did, preview_mode);
}

[[nodiscard]] bool Context::is_lvalue(ExecId eid) {
    const auto vs = Ovld{
        // possible / yes
        [](const ExecDeref& e) -> bool { return !e.read; },
        [](const ExecVariable&) -> bool { return true; },
        // yielding old value is a temporary
        [](const ExecCompoundAssignment& e) -> bool { return !e.yield_old; },
        [this](const ExecMemberAccess& e) -> bool { return is_lvalue(e.owner); },
        [this](const ExecBorrow& e) -> bool { return is_lvalue(e.borrowee); },
        [this](const ExecSubscript& e) -> bool {
            // ptrs, slices, and strs refer to memory elsewhere, so their elements are always
            // lvalues, but array elements live inside the array itself (value-based)
            const auto maybe_base_tid = infer_type_from_exec(e.base);
            if (maybe_base_tid.has_value() && !type(maybe_base_tid.as_id()).holds<TypeArr>()) {
                return true;
            }
            return is_lvalue(e.base);
        },
        [](const ExecSlice&) -> bool { return false; },
        [this](const ExecAssignment& e) -> bool { return is_lvalue(e.lhs); },
        // TODO: these *should* be handled by auto-dereferencing of reference types, otherwise
        // handle specially
        [](const ExecFnCall&) -> bool { return false; },
        [](const ExecBinary&) -> bool { return false; },
        [](const ExecUnary&) -> bool { return false; },
        // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

        // no
        [](const ExecBlock&) -> bool { return false; },
        [](const ExecBranch&) -> bool { return false; },
        [](const ExecReturn&) -> bool { return false; },
        [](const ExecYield&) -> bool { return false; },
        [](const ExecPanic&) -> bool { return false; },
        [](const ExecJump&) -> bool { return false; },
        [](const ExecLoop&) -> bool { return false; },
        [](const ExecUnionInit&) -> bool { return false; },
        [](const ExecVariantInit&) -> bool { return false; },
        [](const ExecStructInit&) -> bool { return false; },
        [](const ExecComptConstant&) -> bool { return false; },
        [](const ExecListLiteral&) -> bool { return false; },
        [](const ExecArrayInit&) -> bool { return false; },
        [](const ExecCast&) -> bool { return false; },
        [](const ExecAddrOf&) -> bool { return false; },
        [](const ExecMatch&) -> bool { return false; },
        [](const ExecMatchBranch&) -> bool { return false; },
        [](const ExecTernaryIf&) -> bool { return false; },
        [](const ExecFnPtr&) -> bool { return false; },
        [](const ExecVariantFieldInit&) -> bool { return false; },
        [](const ExecRange&) -> bool { return false; },
        [](const ExecBuiltinAccess&) -> bool { return false; },
        [](const ExecMove&) -> bool { return false; },
    };
    return exec(eid).visit(vs);
}

builtin_type Context::builtin_usize_type() const {
    assert(pointer_size_bytes() == 8 || pointer_size_bytes() == 4);
    return pointer_size_bytes() == 8 ? builtin_type::u64 : builtin_type::u32;
}

ConstantValue Context::usize_value(uint64_t value) const {
    return pointer_size_bytes() == 8 ? ConstantValue{value}
                                     : ConstantValue{static_cast<uint32_t>(value)};
}

TypeId Context::usize_type() const { return type_for_builtin(builtin_usize_type()); }

builtin_type Context::builtin_isize_type() const {
    assert(pointer_size_bytes() == 8 || pointer_size_bytes() == 4);
    return pointer_size_bytes() == 8 ? builtin_type::i64 : builtin_type::i32;
}

TypeId Context::isize_type() const { return type_for_builtin(builtin_isize_type()); }

TypeId Context::type_for_builtin(builtin_type type) const {
    const auto idx = static_cast<size_t>(type);
    assert(idx < BUILTIN_TYPE_COUNT);
    return builtin_tids[idx];
}

TypeId Context::type_for_var(bool mut) const { return mut ? mut_var_tid : var_tid; }

OptId<ExecId> Context::try_fetch_cached_members_of(DefId did) const {
    return cached_members_of.at(did);
}
OptId<ExecId> Context::try_fetch_cached_statics_of(DefId did) const {
    return cached_statics_of.at(did);
}
void Context::insert_members_of(DefId did, ExecId eid) { cached_members_of.insert(did, eid); }
void Context::insert_statics_of(DefId did, ExecId eid) { cached_statics_of.insert(did, eid); }

bool Context::ensure_has_main_if_exe_build() {
    if (!args.flags[CLI_FLAG_LIB]) {
        const auto cant_find_main = [this] {
            DiagLinker dl{*this};
            dl.link(emplace_diagnostic(Span::entire_file(*this, root_file()),
                                       diag_code::cannot_find_main_function, diag_type::error));
            dl.link(emplace_diagnostic(
                Span::generated(), diag_code::declare_a_main_function_in_the_top_level_namespace,
                diag_type::help));
            dl.link(emplace_diagnostic(Span::generated(), diag_code::pass_lib_to_build_as_a_library,
                                       diag_type::help));
            return true;
        };

        const auto maybe_main = find_main_function();
        if (maybe_main.empty()) {
            return cant_find_main();
        }
        const Def& main_def = this->def(maybe_main.as_id());
        if (!main_def.holds<DefFunction>()) {
            return cant_find_main();
        }
        if (main_def.holds<DefFunction>()) {
            const auto& func = main_def.as<DefFunction>();
            DiagLinker dl{*this};
            bool cooked = false;
            const auto is_args_param = [this, &func] {
                const Type& ty = type(try_decay(type_id(func.param_types.get(0))));
                if (!ty.holds<TypeSlice>()) {
                    return false;
                }
                const Type& inner = type(try_decay(ty.as<TypeSlice>().inner));
                return inner.holds<TypeBuiltin>()
                       && inner.as<TypeBuiltin>().type == builtin_type::str;
            };
            if (func.params.len() > 1 || (func.params.len() == 1 && !is_args_param())) {
                Span span = Span::combine(def(func.params.first()).span,
                                          def(func.params.last_elem()).span);
                dl.link(emplace_diagnostic(name_span_for_def(maybe_main.as_id()),
                                           diag_code::expected_main_have_no_parameters,
                                           diag_type::error));
                dl.link(emplace_diagnostic(span, diag_code::remove, diag_type::help,
                                           DiagnosticSymbolAfterMessage{.sid = symbol_id(span)},
                                           DiagnosticSubCode{.sub_code = diag_code::nothing}));
                cooked = true;
            }
            if (func.return_type
                && (!type(func.return_type.as_id()).holds<TypeBuiltin>()
                    || type(func.return_type.as_id()).as<TypeBuiltin>().type
                           != builtin_type::i32)) {
                dl.link(emplace_diagnostic(name_span_for_def(maybe_main.as_id()),
                                           diag_code::expected_main_to_return_i32_or_nothing,
                                           diag_type::error));
                dl.link(emplace_diagnostic(
                    type(func.return_type.as_id()).span, diag_code::replace_with, diag_type::help,
                    DiagnosticTypeAfterMessage{.tid = type_for_builtin(builtin_type::i32)},
                    DiagnosticSubCode{.sub_code = diag_code::nothing}));
                cooked = true;
            }
            return cooked;
        }
    }
    return false;
}

TypeId Context::drop_normal_type(TypeId tid) {
    const Type ty = type(tid);
    if (ty.holds<TypeArr>()) {
        const TypeArr arr = ty.as<TypeArr>();
        const TypeId inner = drop_normal_type(arr.inner);
        if (inner != arr.inner || ty.mut) {
            return emplace_type(TypeArr{.inner = inner,
                                        .compt_size_expr = arr.compt_size_expr,
                                        .canonical_size = arr.canonical_size},
                                ty.span, false);
        }
        return tid;
    }
    return ty.mut ? emplace_type(ty.value, ty.span, false) : tid;
}

OptId<DefId> Context::drop_glue_for(TypeId tid) {
    if (type_is_copyable(tid)) {
        return {};
    }
    // may hold itself by value, already reported
    if (type_is_poisoned_aggregate(tid)) {
        return {};
    }
    const CanonicalTypeId canon = type(tid).canonical;
    if (const auto cached = canon_tid_to_drop_glue.at(canon)) {
        return cached;
    }
    const TypeId norm_tid = drop_normal_type(tid);
    if (type(norm_tid).canonical != canon) {
        const auto glue = drop_glue_for(norm_tid);
        if (glue) {
            canon_tid_to_drop_glue.insert(canon, glue.as_id());
        }
        return glue;
    }

    const Type ty = type(norm_tid);
    Span span = ty.span;
    if (ty.holds<TypeStruct>()) {
        span = def(ty.as<TypeStruct>().def_id).span;
    } else if (ty.holds<TypeVariant>()) {
        span = def(ty.as<TypeVariant>().def_id).span;
    }
    const TypeId ref_tid = emplace_ref(norm_tid, true, span);
    const DefId self_did = register_def(symbol_id<"self">(), false, false, 0, span, nullptr,
                                        DefVariable{.type_id = ref_tid});
    const LexicalCtx lctx{.scope = root_scope(), .map = MoveMapId{}};
    llvm::SmallVector<ExecId> execs{};
    llvm::SmallVector<DefId> locals{};

    const auto self_var
        = [&] { return emplace_exec(ExecVariable{.def_id = self_did, .type_id = ref_tid}, span); };
    const auto self_place
        = [&] { return emplace_exec(ExecDeref{.dereferenced = self_var(), .mut = true}, span); };
    const auto call = [&](DefId fn_did, ExecId arg) {
        return emplace_exec(ExecFnCall{.callee = emplace_fn_ptr_exec(*this, fn_did, span),
                                       .args = freeze_id_vec({arg})},
                            span);
    };
    const auto drop_place = [&](TypeId place_tid, ExecId place) -> OptId<ExecId> {
        const auto glue = drop_glue_for(place_tid);
        if (!glue) {
            return {};
        }
        return call(glue.as_id(), emplace_exec(ExecBorrow{.borrowee = place, .mut = true}, span));
    };
    const auto drop_members = [&](IdSlice<DefId> members, llvm::SmallVectorImpl<ExecId>& out) {
        for (HirSize i = members.len(); i-- > 0;) {
            const DefId member_did = def_id(members.get(i));
            const auto maybe_var = def(member_did).try_as<DefVariable>();
            if (!maybe_var || def(member_did).statik) {
                continue;
            }
            const auto access
                = emplace_exec(ExecMemberAccess{.owner = self_place(), .member = member_did}, span);
            if (const auto eid = drop_place(maybe_var.value().type_id, access)) {
                out.push_back(eid.as_id());
            }
        }
    };
    const auto block_of = [&](const llvm::SmallVectorImpl<ExecId>& block_execs) {
        return emplace_exec(ExecBlock{emplace_block(Block{
                                .execs = freeze_id_vec(block_execs), .defs = {}, .lctx = lctx})},
                            span);
    };

    DefVisitor def_visitor{*this};
    const auto call_destruct_if_needed = [&](DefId did) {
        if (non_copyable_cause_for_def(did) != did) {
            return;
        }
        const auto maybe_destruct
            = look_up_local_variable(scope_for_def(did), symbol_id<"destruct">());
        if (maybe_destruct) {
            const DefId destruct_did
                = try_func_did(def_visitor.visit_and_resolve_if_needed(maybe_destruct.as_id()));
            if (def(destruct_did).holds<DefFunction>()) {
                execs.push_back(call(destruct_did, self_var()));
            }
        }
    };
    if (ty.holds<TypeStruct>()) {
        const DefId struct_did
            = def_visitor.visit_and_resolve_if_needed(ty.as<TypeStruct>().def_id);
        call_destruct_if_needed(struct_did);
        drop_members(def(struct_did).as<DefStruct>().ordered_members, execs);
    } else if (ty.holds<TypeVariant>()) {
        const DefId variant_did
            = def_visitor.visit_and_resolve_if_needed(ty.as<TypeVariant>().def_id);
        call_destruct_if_needed(variant_did);
        const DefVariant variant = def(variant_did).as<DefVariant>();
        for (const auto didx : variant.ordered_members) {
            const DefId field_did = def_id(didx);
            const auto maybe_field = def(field_did).try_as<DefVariantField>();
            if (!maybe_field) {
                continue;
            }
            llvm::SmallVector<ExecId> then_execs{};
            drop_members(maybe_field.value().members, then_execs);
            if (then_execs.empty()) {
                continue;
            }
            const ExecId discrim
                = emplace_exec(ExecBuiltinAccess{.from = self_place(),
                                                 .kind = builtin_access::variant_discriminant},
                               span);
            const ExecId idx
                = emplace_compt_exec(ExecConst{def(field_did).member_idx}
                                         .try_down_convert_to(variant.type_of_discriminant())
                                         .value(),
                                     span);
            execs.push_back(emplace_exec(
                ExecBranch{
                    .condition = emplace_exec(
                        ExecBinary{.lhs = discrim, .rhs = idx, .op = binary_op::bool_equal}, span),
                    .then_block = block_of(then_execs),
                    .else_block = {}},
                span));
        }
    } else if (ty.holds<TypeArr>()) {
        const TypeArr arr = ty.as<TypeArr>();
        const TypeId idx_tid = emplace_type(type(usize_type()).value, span, true);
        const DefId idx_did = register_def(symbol_id<"i">(), false, false, 0, span, nullptr,
                                           DefVariable{.type_id = idx_tid});
        promote_mention_state_of(idx_did, Def::mention_state::used_and_mutated);
        locals.push_back(idx_did);
        const auto idx_var = [&] {
            return emplace_exec(ExecVariable{.def_id = idx_did, .type_id = idx_tid}, span);
        };
        const auto usize_const = [&](uint64_t value) {
            return emplace_compt_exec(
                ExecConst{ConstantValue{value}}.try_down_convert_to(builtin_usize_type()).value(),
                span);
        };
        execs.push_back(
            emplace_exec(ExecAssignment{.lhs = idx_var(), .rhs = usize_const(0)}, span));
        const auto elem_drop = drop_place(
            arr.inner, emplace_exec(ExecSubscript{.base = self_place(), .index = idx_var()}, span));
        execs.push_back(emplace_exec(
            ExecLoop{.condition = emplace_exec(ExecBinary{.lhs = idx_var(),
                                                          .rhs = usize_const(arr.canonical_size),
                                                          .op = binary_op::less_than},
                                               span),
                     .body = block_of(llvm::SmallVector<ExecId>{elem_drop.as_id()}),
                     .update = emplace_exec(ExecCompoundAssignment{.lhs = idx_var(),
                                                                   .rhs = usize_const(1),
                                                                   .op = binary_op::plus,
                                                                   .yield_old = false},
                                            span),
                     .has_break = false},
            span));
    }

    const DefId glue_did
        = register_def(symbol_id("drop " + type_to_string_without_muts(*this, norm_tid)), false,
                       false, 0, span, nullptr,
                       DefFunction{.params = freeze_id_vec({self_did}),
                                   .param_types = freeze_id_vec({ref_tid}),
                                   .locals = freeze_id_vec(locals),
                                   .return_type = {},
                                   .body = block_of(execs),
                                   .maybe_generic_args = {},
                                   .drop_glue = true});
    promote_mention_state_of(glue_did, Def::mention_state::used);
    promote_mention_state_of(self_did, Def::mention_state::used_and_mutated);
    record_function_def(glue_did);
    canon_tid_to_drop_glue.insert(canon, glue_did);
    return glue_did;
}

} // namespace hir
