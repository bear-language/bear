//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef BEARC_COMPILER_HIR_RUN_TIME_EXPR_SOLVER_HPP
#define BEARC_COMPILER_HIR_RUN_TIME_EXPR_SOLVER_HPP

#include "compiler/ast/expr.h"
#include "compiler/ast/stmt_slice.h"
#include "compiler/hir/context.hpp"
#include "compiler/hir/def_visitor.hpp"
#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/expr_solver.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/inline_id_map.hpp"
#include "compiler/hir/scope.hpp"
#include "llvm/ADT/STLFunctionalExtras.h"
#include <cassert>
#include <cstdint>

namespace hir {

class RuntimeSolver {
    DefVisitor& def_visitor;
    Context& context;
    /// the function whose body this solves, if it's in one
    OptId<DefId> fn_did;
    HirSize closure_cnt{};
    llvm::SmallVector<DefId> locals;
    OptId<TypeId> return_tid{};
    IdSlice<DefId> params{};
    OptId<ExecId> current_loop_block_eid{};
    bool current_loop_has_break{};
    OptId<MoveMapId> current_loop_base_map{};
    llvm::SmallVector<MoveMapId>* current_loop_exit_maps{};
    llvm::SmallVector<MoveMapId>* current_loop_back_edge_maps{};
    HirSize loop_drop_depth{};
    bool inside_loop_header{};
    bool inside_compt_for{};

    struct Owned {
        DefId did;
        OptId<ExecId> init;
        ExecId lhs;
        ExecId rhs;
        OptId<DefId> flag;
        bool conditional{};
        bool dropped{}; // on some path so far
    };
    llvm::SmallVector<Owned> owned;
    BackedInlineIdMap<DefId, CountId> owned_idx;
    llvm::SmallVector<DefId> live_defs;
    llvm::SmallVector<DefId> stmt_temps;
    struct PendingPackMove {
        ExecId reserved;
        ExecId place;
        DefId tmp;
        TypeId tid;
        DefId member;
        Span span;
    };
    llvm::SmallVector<PendingPackMove> pending_pack_moves;
    /// a drop whose exec is filled in once the operands evaluated before it are solved
    struct DeferredDrop {
        ExecId reserved;
        DefId did;
        Span span;
    };
    /// an operand solved before a skipped one that's evaluated first
    struct EarlyOperand {
        ExecId value;
        MoveMapId moves;
        llvm::SmallVector<ExecId> uses;
        llvm::SmallVector<DefId> live_defs;
    };
    /// operands of one expression that can only be solved after later ones
    struct SkippedOperands {
        MoveMapId map;
        bool solving_later_ones{true};
        /// each with what stands for it in `live_defs`
        llvm::SmallVector<std::pair<const ast_expr_t*, DefId>, 2> operands{};
        llvm::SmallVector<DeferredDrop> drops{};
        /// variables used so far by the later operand being solved
        llvm::SmallVector<ExecId> uses{};
        llvm::SmallVector<EarlyOperand> early{};
    };
    llvm::SmallVector<SkippedOperands, 0> skipped;
    HirSize conditional_depth{};
    static constexpr size_t MAX_COMPT_FOR_ITERATIONS = 512;

    struct MatchCtx {
        OptId<TypeId> result_tid;
        MoveMapId base_map;
        HirSize drop_depth;
        llvm::SmallVector<MoveMapId> exit_maps;
        bool poisoned;
    };
    MatchCtx* current_match{};
    /// a closure's return type comes from its first `return`
    bool deducing_return{};
    /// stays set after the first `return`
    bool has_deduced_return{};
    /// a closure body's solver point to the solver of the body around it
    const RuntimeSolver* enclosing{};

    struct InProgressBlock {
        llvm::SmallVector<DefId> defs;
        llvm::SmallVector<ExecId> execs;
        constexpr void push_back_exec(ExecId eid) { execs.push_back(eid); }
    };

    struct IsDecompTarget {
        LexicalCtx then_lctx;
        InProgressBlock& then_block;
    };

  public:
    [[nodiscard]] RuntimeSolver(Context& ctx, DefVisitor& def_visitor, OptId<DefId> fn_did = {})
        : def_visitor{def_visitor}, context{ctx}, fn_did{fn_did} {}

    RuntimeSolver(const RuntimeSolver&) = delete;
    RuntimeSolver& operator=(const RuntimeSolver&) = delete;
    ~RuntimeSolver();

    [[nodiscard]] Context& get_context() { return this->context; }

    [[nodiscard]] DefVisitor& get_def_visitor() { return this->def_visitor; }

    [[nodiscard]] llvm::SmallVector<DefId>& get_locals() { return this->locals; }

    void set_return_type(OptId<TypeId> maybe_tid) { this->return_tid = maybe_tid; }

    void reset_return_type() { this->return_tid = {}; }

    void set_params(IdSlice<DefId> params);

    [[nodiscard]] ExecId finish_fn_body(ExecId body_eid, LexicalCtx lctx);

    [[nodiscard]] ExecId finish_fn_expr_body(ExecId value_eid, LexicalCtx lctx, Span span);

    void ban_returning_ref_to_local(ExecId returnee_eid);

    [[nodiscard]] OptId<TypeId> resolve_type(FileId fid, LexicalCtx lctx, const ast_type_t* type);

    [[nodiscard]] OptId<ExecId> solve_expr(FileId fid, ScopeId scope, const ast_expr_t* expr,
                                           TypeId into_tid);

    [[nodiscard]] OptId<ExecId> solve_expr(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);

    [[nodiscard]] OptId<ExecId> solve_expr(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                           TypeId into_tid);

    [[nodiscard]] OptId<ExecId> solve_expr(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                           OptId<TypeId> maybe_into_tid);

    [[nodiscard]] OptId<ExecId> solve_expr(FileId fid, ScopeId scope, const ast_expr_t* expr);

    [[nodiscard]] OptId<ExecId> solve_place(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> solve_addressable(FileId fid, LexicalCtx lctx,
                                                  const ast_expr_t* expr);

    [[nodiscard]] OptId<ExecId> consume(LexicalCtx lctx, ExecId eid);

    /// an operand that's been evaluated while the ones after it are solved
    struct HeldOperand {
        ExecId value;
        ExecId held;
        DefId tmp;
    };
    /// owns `eid` in a temporary, so that an early exit in a later operand drops it
    [[nodiscard]] std::optional<HeldOperand> hold_operand(ExecId eid);
    /// ends the hold, undoing the temporary if no exit needed it
    void release_operand(const HeldOperand& operand);

    /// exits in the operands after `expr` will drop what solving it ends up making
    void skip_operand(const ast_expr_t* expr, MoveMapId map, bool first);
    /// notes `eid` as solved early, past `live_depth`, giving the move map for the next operand
    [[nodiscard]] MoveMapId note_early_operand(ExecId eid, MoveMapId moves, size_t live_depth);
    void finish_skipping();
    /// catches up with an early operand, now that everything evaluated before it is solved
    [[nodiscard]] bool reach_early_operand(ExecId eid, MoveMapId map);
    /// reports a use of `var` if it's moved
    [[nodiscard]] bool check_not_moved(ExecId var, MoveMapId map);
    /// fills in the drops that waited on `expr`, which made the live defs past `live_depth`
    void settle_skipped_operand(const ast_expr_t* expr, size_t live_depth);
    [[nodiscard]] size_t live_depth() const noexcept { return live_defs.size(); }

    [[nodiscard]] OptId<ExecId> materialize(ExecId eid, bool mut, bool movable = false);
    [[nodiscard]] bool try_expand_runtime_pack(ExecId place_eid, IdSlice<DefId> members, Span span,
                                               llvm::SmallVectorImpl<ExecId>& out);
    [[nodiscard]] OptId<ExecId> resolve_pack_elem(LexicalCtx lctx, const ast_expr_t* expr);

    [[nodiscard]] OptId<TypeId> infer_type_from_exec(ExecId eid) {
        return context.infer_type_from_exec(eid);
    }

    [[nodiscard]] OptId<ExecId> solve_block_requiring_return(FileId fid, LexicalCtx lctx,
                                                             ast_slice_of_stmts_t stmts, Span span);

    [[nodiscard]] OptId<ExecId> solve_block(FileId fid, LexicalCtx lctx, ast_slice_of_stmts_t stmts,
                                            Span span, bool require_return = false);

    [[nodiscard]] OptId<ExecId> solve_block(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt,
                                            bool require_return = false);

    /// lowers generic args, like ::<i32, 123> or ::i32, etc.
    ///
    /// fid - FileId containing the lexical generic args
    /// scope - ScopeId containing the lexical generic args
    /// gen_args - generic arg ast nodes
    /// need_layout_info = false - bool indicating if the nested types inside the args need
    /// need_layout_info
    [[nodiscard]] OptId<GenericArgIdSliceId>
    lower_generic_args(FileId fid, ScopeId scope, ast_slice_of_generic_args_t gen_args,
                       bool need_layout_info = false);

  private:
    enum class storage : uint8_t {
        non_static = 0,
        statik,
    };

    enum class compt : uint8_t {
        non_compt = 0,
        compt,
    };

    enum class for_each_src : uint8_t {
        iterator,
        indexable,
        range,
    };

    using LoopPrelude
        = llvm::function_ref<bool(ExecId loop_eid, LexicalCtx body_lctx, InProgressBlock& prelude)>;

    /// internally handles all ast_stmt_t statement types
    ///
    /// - fid   - current file id
    /// - lctx  - current lexical context
    /// - block - an InProgressBlock& which is modified by reference where any newly introduced defs
    /// and/or execs will be emplaced.
    /// - storage - indicates static vs non_static
    /// - compt - indicates compt vs non_compt
    /// - align - indicates desired alignment (0 is default alignment)
    ///
    /// returns the ExecId corresponding to the statement (if one
    /// exists for the given statement; if more than one exec is produced, the final emitted exec
    /// will be returned; this is most helpful for determining issues where blocks should end with a
    /// return or yield statement)
    OptId<ExecId> handle_stmt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                              const ast_stmt_t* stmt, storage storage = storage::non_static,
                              compt compt = compt::non_compt, uint8_t align = 0);
    OptId<ExecId> handle_stmt_impl(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                   const ast_stmt_t* stmt, storage storage, compt compt,
                                   uint8_t align);
    void finish_stmt_temps(InProgressBlock& block, LexicalCtx lctx, size_t depth,
                           OptId<ExecId> stmt_eid);
    OptId<ExecId> handle_return(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                const ast_stmt_t* stmt);
    OptId<ExecId> handle_use(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt);
    [[nodiscard]] OptId<ExecId> handle_any_typed_expr(FileId fid, LexicalCtx lctx,
                                                      const ast_expr_t* expr);
    /// whether this is a param or local of the body being solved
    [[nodiscard]] bool owns(DefId did) const;
    /// reports a closure using a runtime variable of an enclosing body
    [[nodiscard]] bool is_capture(ExecId eid);
    [[nodiscard]] OptId<ExecId> handle_any_id(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                              bool check_moved = true,
                                              OptId<TypeId> maybe_into_tid = {},
                                              bool keep_compt_variable = false);
    [[nodiscard]] OptId<ExecId> handle_any_generic_id(FileId fid, LexicalCtx lctx,
                                                      const ast_expr_t* expr);
    OptId<ExecId> handle_compt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                               const ast_stmt_t* stmt, uint8_t align = 0);
    OptId<ExecId> handle_static(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                const ast_stmt_t* stmt, storage storage = storage::non_static,
                                compt compt = compt::non_compt, uint8_t align = 0);
    OptId<ExecId> handle_alignas(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                 const ast_stmt_t* stmt, storage storage, compt compt,
                                 uint8_t align);
    OptId<ExecId> handle_var_decl(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                  const ast_stmt_t* stmt, storage storage, compt compt,
                                  uint8_t align);
    OptId<ExecId> handle_var_init_decl(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                       const ast_stmt_t* stmt, storage storage, compt compt,
                                       uint8_t align);
    OptId<ExecId> handle_deftype(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt);
    /// block statement handler that emplaces the block's ExecId (when valid) inside of a current
    /// in-progress block
    OptId<ExecId> handle_block(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                               const ast_stmt_t* stmt);

    OptId<ExecId> handle_expr_stmt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                   const ast_stmt_t* stmt);
    OptId<ExecId> handle_break(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                               const ast_stmt_t* stmt);
    OptId<ExecId> handle_continue(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                  const ast_stmt_t* stmt);
    OptId<ExecId> handle_yield(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                               const ast_stmt_t* stmt);
    [[nodiscard]] std::optional<bool> try_compt_bool(ExecId eid);
    [[nodiscard]] std::optional<bool> solve_compt_condition(FileId fid, LexicalCtx lctx,
                                                            const ast_expr_t* cond);
    /// solves a loop (condition, body, and optional update) and returns the ExecLoop's ExecId
    /// without emplacing it into any block
    OptId<ExecId> solve_loop(FileId fid, LexicalCtx lctx, Span span, const ast_expr_t* cond_expr,
                             const ast_expr_t* update_expr, const ast_stmt_t* body_stmt);
    OptId<ExecId> solve_loop_core(FileId fid, LexicalCtx lctx, Span span,
                                  OptId<ExecId> maybe_cond_eid, bool cooked,
                                  const ast_expr_t* update_expr, const ast_stmt_t* body_stmt,
                                  LoopPrelude prelude = {}, bool cond_reruns_in_lctx_map = false,
                                  OptId<ExecId> cond_prelude = {});
    OptId<ExecId> handle_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                const ast_stmt_t* stmt);
    OptId<ExecId> handle_for_compt(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                   const ast_stmt_t* stmt);
    /// fallback after a "not iterable" error: solves the body with the each var bound to its
    /// written (possibly implicit) type
    OptId<ExecId> solve_non_iterable_for_in(FileId fid, LexicalCtx lctx, const ast_stmt_t* stmt);
    OptId<ExecId> solve_range_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                     const ast_stmt_t* stmt, ExecId range_eid);
    OptId<ExecId> solve_indexable_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                         const ast_stmt_t* stmt, ExecId seq_eid);
    /// a struct is iterated directly when it's an `Iterator`, otherwise thru the iterator from
    /// `iter` (`&s`), `iter_mut` (`&mut s`), or `into_iter` (`s`)
    OptId<ExecId> solve_struct_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                      const ast_stmt_t* stmt, ExecId iterable_eid);
    OptId<ExecId> solve_iterator_for_in(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                                        const ast_stmt_t* stmt, ExecId iterable_eid);
    [[nodiscard]] bool bind_for_each_var(FileId fid, LexicalCtx body_lctx, InProgressBlock& prelude,
                                         const ast_param_t* param, ExecId elem_eid,
                                         for_each_src src, ExecId iterable_eid);
    DefId emplace_hidden_local(InProgressBlock& block, SymbolId name, TypeId tid, Span span,
                               OptId<ExecId> maybe_init_eid);
    [[nodiscard]] ExecId emplace_block_exec(InProgressBlock& block, LexicalCtx lctx, Span span);
    void push_local(InProgressBlock& block, DefId did);
    [[nodiscard]] ExecId emplace_init(DefId did, ExecId lhs, ExecId rhs, Span span);
    void push_owned(Owned o);
    [[nodiscard]] Owned* find_owned(DefId did);
    [[nodiscard]] OptId<DefId> drop_flag_for(DefId did);
    [[nodiscard]] OptId<ExecId> drop_place(ExecId place, TypeId tid, Span span);
    [[nodiscard]] ExecId set_flag(DefId flag, bool value, Span span);
    void push_flag_resets(InProgressBlock& block, size_t depth, Span span);
    [[nodiscard]] OptId<ExecId> wrap_temps(LexicalCtx lctx, size_t depth, OptId<ExecId> maybe_eid);
    [[nodiscard]] OptId<ExecId> drop_exec(DefId did, MoveMapId map, Span span);
    void push_drops(InProgressBlock& block, llvm::ArrayRef<DefId> defs, MoveMapId map, Span span);
    ExecId push_return(InProgressBlock& block, LexicalCtx lctx, OptId<ExecId> value, Span span);
    [[nodiscard]] OptId<ExecId> push_exit_drops(InProgressBlock& block, LexicalCtx lctx,
                                                HirSize depth, OptId<ExecId> value, Span span);
    void diag_not_iterable(Span span, OptId<TypeId> maybe_tid, diag_code help);
    OptId<ExecId> handle_while(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                               const ast_stmt_t* stmt);
    OptId<ExecId> handle_for(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                             const ast_stmt_t* stmt);
    OptId<ExecId> handle_if(FileId fid, LexicalCtx lctx, InProgressBlock& block,
                            const ast_stmt_t* stmt);

    [[nodiscard]] OptId<ExecId> handle_literal(FileId fid, const ast_expr_t* expr);

    /// tries to convert to the corret type if possible, otherwise returns the value of the
    /// incorrect type (the behavior is done this way so diagnostics can be externally managed)
    [[nodiscard]] OptId<ExecId> handle_literal(FileId fid, const ast_expr_t* expr, TypeId into_tid);

    [[nodiscard]] OptId<ExecId> handle_struct_or_union_init(FileId fid, LexicalCtx lctx,
                                                            const ast_expr_t* expr,
                                                            OptId<TypeId> maybe_into_tid);
    [[nodiscard]] OptId<ExecId> handle_list_literal(FileId fid, LexicalCtx lctx,
                                                    const ast_expr_t* expr,
                                                    OptId<TypeId> maybe_into_tid);
    [[nodiscard]] OptId<ExecId> handle_grouping(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                                OptId<TypeId> maybe_into_tid) {
        assert(expr->type == AST_EXPR_GROUPING);
        return solve_expr(fid, lctx, expr->expr.grouping.expr, maybe_into_tid);
    }
    [[nodiscard]] OptId<ExecId> handle_tuple_init(FileId fid, LexicalCtx lctx,
                                                  const ast_expr_t* expr,
                                                  OptId<TypeId> maybe_into_tid = {});
    [[nodiscard]] OptId<ExecId> handle_fn_call(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                               OptId<TypeId> maybe_into_tid = {});
    [[nodiscard]] OptId<ExecId> handle_match(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                             OptId<TypeId> maybe_into_tid);

    /// an intrinsic `Opt` or `Res`
    struct Tryable {
        DefId variant;
        DefId ok_field;
        DefId fail_field;
        bool is_opt;
    };
    [[nodiscard]] std::optional<Tryable> as_tryable(TypeId tid);
    /// desugars to a match that yields the payload, or else returns early
    [[nodiscard]] OptId<ExecId> handle_try(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    /// the only member of a variant's field
    [[nodiscard]] DefId payload_did(DefId field_did);
    [[nodiscard]] TypeId payload_tid(DefId field_did);
    /// moves (or copies) the only member of a matched variant's active field out of it
    [[nodiscard]] OptId<ExecId> take_payload(LexicalCtx branch_lctx, InProgressBlock& block,
                                             ExecId variant_eid, DefId field_did, Span span);
    /// what a failed `try` returns when there's no `or_return`
    [[nodiscard]] OptId<ExecId> propagate_failure(LexicalCtx branch_lctx, InProgressBlock& block,
                                                  ExecId variant_eid, const Tryable& tried,
                                                  const Tryable& returned, Span span);

    void link_return_type_note(DiagLinker& dl);
    /// the constant that a variant's discriminant equals when `field_did` is active
    [[nodiscard]] ExecId emplace_discriminant(DefId variant_did, DefId field_did, Span span);

    struct Scrutinee {
        ExecId value;
        /// where to read the payload from
        ExecId place;
        OptId<DefId> tmp;
    };
    /// the most that a pattern does with the payload, in increasing order
    enum class payload_use : uint8_t { none, borrow, borrow_mut, move };
    /// copying a payload only counts as borrowing it
    [[nodiscard]] payload_use payload_use_of(const ast_expr_t* pattern, DefId field_did) const;
    /// puts what's being matched in a temporary if its payload gets bound and it isn't a variable,
    /// or a reference to it if it's a place that nothing gets moved out of
    [[nodiscard]] std::optional<Scrutinee> hold_scrutinee(LexicalCtx lctx, ExecId eid,
                                                          payload_use use, Span span);

    void deduce_return_type(ExecId value_eid);
    [[nodiscard]] OptId<ExecId> handle_closure(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_ternary_if(FileId fid, LexicalCtx lctx,
                                                  const ast_expr_t* expr,
                                                  OptId<TypeId> maybe_into_tid);
    [[nodiscard]] bool decompose_variant(FileId fid, LexicalCtx branch_lctx, InProgressBlock& block,
                                         const ast_expr_t* decomp_expr, DefId variant_field_did,
                                         ExecId variant_eid);
    [[nodiscard]] OptId<ExecId> handle_borrow(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    void diag_not_yet_implemented(Span span);
    DiagRange warn_short_circuit(FileId fid, const ast_expr_t* expr, bool always);
    std::optional<DiagRange> try_warn_suspicious_assignment_in_cond(ExecId eid);
    [[nodiscard]] OptId<ExecId> handle_addr_of(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> solve_intrinsic_ptr(FileId fid, LexicalCtx lctx,
                                                    const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_ptr_write(FileId fid, LexicalCtx lctx,
                                                 const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_panic(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                             OptId<TypeId> maybe_into_tid = {});
    /// `true if cond else @panic(msg)` in debug, else just `true`
    [[nodiscard]] OptId<ExecId> handle_assert(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_forget(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_forward(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_ptr_read(FileId fid, LexicalCtx lctx,
                                                const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_preunary(FileId fid, LexicalCtx lctx,
                                                const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_postunary(FileId fid, LexicalCtx lctx,
                                                 const ast_expr_t* expr);
    /// handles explicit pointer dereference, ptr.*
    [[nodiscard]] OptId<ExecId> handle_deref(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    /// lowers ++/-- (pre or post) into an ExecCompoundAssignment of the operand with a constant 1
    [[nodiscard]] OptId<ExecId> handle_inc_dec(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                               unary_op op, bool post);
    [[nodiscard]] OptId<ExecId> handle_binary_expr(FileId fid, LexicalCtx lctx,
                                                   const ast_expr_t* expr,
                                                   OptId<TypeId> maybe_into_tid = {});

    [[nodiscard]] OptId<ExecId> handle_assign(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_is(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                          IsDecompTarget* decomp_target = nullptr);
    [[nodiscard]] OptId<ExecId> handle_as(FileId fid, LexicalCtx lctx, const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_subscript(FileId fid, LexicalCtx lctx,
                                                 const ast_expr_t* expr);
    [[nodiscard]] OptId<ExecId> handle_slice_subscript(FileId fid, LexicalCtx lctx,
                                                       const ast_expr_t* expr, ExecId base_eid,
                                                       TypeId base_tid,
                                                       const ast_expr_t* range_expr);

    [[nodiscard]] OptId<ExecId> handle_access(FileId fid, LexicalCtx lctx, const ast_expr_t* expr,
                                              access_op op, OptId<TypeId> maybe_into_tid);
    [[nodiscard]] OptId<ExecId> scale_ptr_offset(TypeId ptr_tid, ExecId offset_eid);
    [[nodiscard]] bool guard_compt_rhs_operand(builtin_type lhs_bt, binary_op op, ExecId rhs_eid);
    [[nodiscard]] OptId<ExecId> solve_binary_exec(ExecId lhs_eid, binary_op op, ExecId rhs_eid,
                                                  Span span);
    [[nodiscard]] OptId<ExecId> handle_arithmetic_logical_or_bool_binary(FileId fid,
                                                                         LexicalCtx lctx,
                                                                         const ast_expr_t* expr,
                                                                         binary_op op);
};

static_assert(IsExprSolver<RuntimeSolver>);

} // namespace hir

#endif // !BEARC_COMPILER_HIR_RUN_TIME_EXPR_SOLVER_HPP
