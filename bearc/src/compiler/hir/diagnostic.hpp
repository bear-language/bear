//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_HIR_DIAGNOSTIC_HPP
#define COMPILER_HIR_DIAGNOSTIC_HPP

#include "compiler/hir/exec_ops.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/span.hpp"
#include "compiler/hir/type.hpp"
#include "compiler/hir/variant_helpers.hpp"
#include <cstdint>
#include <variant>
namespace hir {

class Context;
enum class diag_code : uint16_t {
    // nothing ("")
    nothing,
    // actionable
    replace_with,
    remove,
    add,
    did_you_mean_colon,
    // ^^^^^^^^
    imported_file_dne,
    import_path_is_colon,
    imports_are_solved_before_other_declarations,
    redefined_symbol_colon,
    previous_def_here,
    no_matching_struct_for_method,
    capitalized_mod,
    lowercase_structure,
    invalid_extern_lang,
    cyclical_import,
    empty_variant,
    empty_union,
    circular_definition_layout_cannot_be_resolved,
    circular_definition_passes_thru,
    circular_definition_origin,
    cannot_resolve_value_at_compt,
    cannot_convert_type,
    cannot_resolve_at_compt,
    compt_variable_should_be_immutable,
    must_initialize_global_variable,
    cannot_init_with_non_compt_value,
    declared_here_without_compt,
    is_not_a_compile_time_constant,
    use_of_undeclared_identifier,
    use_of_undeclared_mod,
    not_declared_in_this_scope,
    invalid_alignas,
    alignas_expr_must_be_a_valid_uint_lit,
    multiple_alignas_on_one_def,
    redundant_compt_qualifier,
    redundant_static_qualifier,
    compt_generic_structs_not_possible,
    this_feature_is_planned,
    not_a_struct,
    declared_here,
    struct_field_not_initialized,
    struct_fields_not_initialized,
    cannot_convert_expression_to_type,
    field_initializer_does_not_match_field,
    too_many_initializers_given_for_struct_init,
    compt_values_cannot_be_moved,
    var_cannot_be_part_of_a_scoped_identifier,
    cannot_convert_value_of_type,
    cannot_mutate_compt_const,
    cannot_cast_expr_to_type,
    guaranteed_narrowing_of_compt_value,
    invalid_operand_for_binary_expression,
    invalid_operands_for_binary_expression,
    type_is_not_resolvable_at_compt,
    is_declared_hid,
    a_compt_variable_should_be_explicitly_initialized,
    all_runtime_glob_and_mem_vars_need_compt_init,
    incompatible_types_for_binary_expression,
    incompatible_types_for_binary_operator_colon,
    dividing_by_zero_at_compt_is_illegal,
    integer_overflow_at_compt_is_illegal_for_signed_type,
    shift_amount_out_of_range_at_compt_is_illegal_for_type,
    invalid_cast,
    parentheses_should_be_used_for_chained_casts,
    in_generic_instantiation_requested_here,
    operator_not_viable_at_compt,
    immutable_value_is_not_assignable,
    value_is_not_contextually_convertible_to,
    invalid_operand_for_unary_expression,
    mismatched_types_in_list_literal,
    value_is_of_type,
    is_of_type,
    array_cannot_have_size_zero,
    cannot_repeat_value_of_non_copyable_type,
    compt_array_init_is_too_large,
    cannot_infer_type_of_expression_at_compt,
    static_assertion_failed,
    static_assertion_failed_colon,
    value_not_a_struct,
    value_does_not_refer_to_a_member,
    id_does_not_name_a_member_variable_of,
    id_names_a_non_mem_thru_dot_for,
    scoped_identifer_not_allowed_here,
    condition_is_false,
    compt_mut_methods_are_not_permitted,
    compt_expression_functions_can_only_act_on_immut_vals,
    compt_function_does_not_yield_a_pure_expr,
    declare_using_pure_expression_syntax_replacing_body_with,
    invalid_binary_operator,
    compt_expressions_do_not_have_addrs_so_no_ptrs,
    value_is_not_a_pointer,
    expected_a_fn_ptr_type,
    id_does_not_name_a_method_of,
    not_a_member_variable,
    value_is_not_callable,
    not_a_function,
    expected,
    only_message_value_is_meaningful,
    compt_vars_should_not_be_move_initialized,
    compile_time_constant_cannot_be_moved,
    value_is_a_compile_time_constant,
    called_here,
    pointers_are_not_assignable_at_compt,
    compt_values_cannot_be_mut_borrowed,
    cannot_evaluate_non_pure_expr_fn_at_compt,
    cannot_access_a_member_value,
    tried_to_call_property,
    value_is_a_compt_list_holding_type,
    value_is_a_struct_of_type,
    should_have_explicit_type,
    should_have_explicit_type_since_it_has_no_initializer,
    non_compt_function_params_must_have_explicit_types,
    type_deduction_not_legal_here,
    use_a_generic_function_parameter_and_specify_it_as_a_type,
    function_signature_does_not_match_contract,
    not_a_contract,
    invalid_contract,
    has_return_type_but_contracts_function_does_not,
    does_not_have_return_type_but_contracts_function_does,
    declared_in_contract_here,
    does_not_name_associated_type,
    associated_type_first_deduced_here_as,
    associated_type_deduced_as,
    associated_type_named_here_as,
    does_not_satisfy_requires_clause_of,
    requires_clause_is_false,
    is_unavailable_since_its_requires_clause_is_false,
    invalid_return_type,
    return_type_must_be_an_explicit_type,
    replace_occurences_of_var_with_an_explicit_type,
    immutable_reference_to_mut_value_is_malformed,
    redundant_mut_reference_to_mut_value,
    already_has_contract,
    cannot_opt_out_of_contracts_here,
    first_satisfied_here,
    defined_in_this_contract_impl,
    contracts_cannot_be_implemented_for_reference_types,
    destruct_can_only_be_implemented_for_structs_and_variants,
    should_be_declared_compt,
    should_not_be_declared_compt,
    too_many_initializers_for_union,
    union_initializers_must_only_set_one_field,
    too_few_inits_for_union,
    does_not_name_a_field_of_union,
    compt_union_does_not_hold_field,
    compt_union_holds_field,
    raw_use_of_variant_field,
    variant_fields_cannot_be_used_as_types_outside_of_a_variant,
    invalid_variant_init_for_field,
    not_a_variant,
    cannot_use_is_for_non_variant_values,
    value_does_not_name_a_valid_pattern,
    identifer_does_not_name_a_valid_pattern,
    not_a_variant_field,
    implicit_variant_field_must_have_one_member,
    is_not_a_variation_of_variant,
    is_a_field_of_variant,
    variant_decomposition_not_allowed_here,
    invalid_pattern,
    else_match_branch_should_come_last,
    duplicate_else_match_branch,
    duplicate_match_pattern,
    match_expression_is_not_exhaustive,
    does_not_consider,
    match_expression_may_not_be_exhaustive,
    add_an_else_branch,
    too_many_decompositions_for_variant,
    cannot_match_type_for_decomposed_variant_from,
    cannot_decompose_multiple_variants_on_the_same_match_arm,
    does_not_take_generic_arguments,
    is_not_generic,
    gen_arg_expected_a_value_expression_not_a_type,
    should_a_compt_value_of_type,
    does_not_have_contract,
    gen_arg_expected_a_type_not_a_value_expression,
    generic_argument_expected_value_of_type,
    in_generic_instantiated_here,
    in_generic_instantiation_of_type,
    raw_use_of_generic_type,
    raw_use_of_generic_contract,
    no_generic_args_provided_for,
    pack_param_must_have_a_tuple_type,
    pack_params_are_not_allowed_in_prototypes_or_c_functions,
    pack_expansion_is_only_allowed_as_a_function_argument,
    cannot_expand_value_of_type,
    only_tuples_and_structs_can_be_expanded,
    cannot_expand_a_struct_with_a_destructor,
    cannot_expand_an_empty_temporary,
    mut_has_no_effect_on_a_tuple_member,
    has_value_generic_params_which_struct_apply_generic_cannot_apply,
    has_a_member_count_not_a_multiple_of_the_generic_param_count_of,
    param_binding_generic_expected_type,
    arg_does_not_match_bound_generic,
    use_of_undeclared_type,
    declared_here_without_necessary_contracts,
    invalid_type_for_generic_paramter,
    generic_parameter_variable_must_be_immutable,
    raw_use_of_generic_function,
    out_of_line_scoped_member_functions_not_allowed_for_generic_structs,
    instead_take_the_generic_struct_as_a_first_argument,
    declared_here_as_generic,
    cannot_infer_type_for_initializer,
    explicitly_specify_the_type_by_providing_its_name_before_the_braces,
    circular_generic_instantiation,
    too_many_generic_instantiations,
    free_function_taking_zero_arguments_called_as_method,
    declared_here_as_constrained_generic_parameter,
    declared_here_as_compt_fn_pointer,
    cannot_use_definition_with_a_generic_parent,
    use_a_deftype_to_create_a_simpler_type_alias_for_a_specialized_generic_type,
    deftypes_take_the_form_of,
    cannot_assign_compt_value_to_mutable_ref_type,
    cannot_assign_compt_value_to_mutable_slice_type,
    compt_declarations_should_not_be_ref_type,
    should_not_be_declared_hid,
    matching_on_floats_may_cause_unintended_behavior,
    pattern_can_never_match_matched_value,
    matched_value_is_of_type,
    pattern_is_of_type,
    existing_pattern_of_same_value_here,
    overlapping_range_patern,
    existing_pattern_with_overlapping_range_here,
    pattern_exceeds_range_of_matched_type,
    empty_range_pattern,
    overlapping_pattern,
    variadic_type_not_allowed_here,
    variadic_types_are_only_allowed_in_the_last_paramter_of_a_function,
    invalid_escape_sequence,
    oversized_escape_sequence,
    cannot_deduce_generic_paramters_for_function,
    cannot_deduce_generic_parameters_for_struct,
    cannot_deduce_generic_parameters_for_variant,
    takes_no_arguments,
    does_not_have_contract_default_so_an_initial_value_is_needed,
    reference_does_not_have_an_explicit_initializer,
    function_may_not_return_a_value_in_all_control_flow_paths,
    end_function_body_with_a_return_statement,
    function_has_return_type,
    code_is_unreachable_following_a_block_terminating_statement,
    block_terminating_statement_here,
    match_branch_block_does_not_yield_a_value,
    end_block_with_a_yield_statement,
    function_expected_return_value,
    compt_vars_are_implicitly_static,
    aligning_a_compt_variable_does_nothing,
    alignas_value_should_be_a_power_of_2,
    redundant_maybe_zero_sized_qualifier,
    maybe_zero_sized_only_applies_to_struct_members,
    function_does_not_return_a_value,
    break_statement_outside_of_loop,
    continue_statement_outside_of_loop,
    break_statement_inside_of_loop_header,
    continue_statement_inside_of_loop_header,
    break_statement_inside_of_compt_for,
    continue_statement_inside_of_compt_for,
    value_is_not_iterable,
    for_compt_iterates_over_compt_lists_strs_and_ranges,
    for_in_iterates_over_iterators_arrays_slices_strs_and_ranges,
    write_the_range_directly_in_the_for_statement,
    maximum_compt_for_iterations_exceeded,
    use_of_moved_value,
    value_moved_here,
    cannot_move_out_of_a_member_or_element_of_non_copyable_type,
    cannot_move_out_of_a_dereferenced_value_of_non_copyable_type,
    cannot_move_out_of_a_static_variable_of_non_copyable_type,
    value_declared_outside_of_loop_is_moved_inside_of_loop,
    cannot_explicitly_call_destruct,
    use_drop_to_destruct_a_value_early,
    struct_indexing_requires_a_constant_u32_value,
    requested_struct_member, // fragment, not a diag on its own
    is_not_a_type,
    is_never_used,
    this_diag_has_been_reemitted_due_to_criticality,
    empty_block_does_nothing,
    value_is_not_indexable,
    value_is_not_sliceable,
    slice_range_starts_after_it_ends,
    cannot_dereference_pointer_at_compile_time,
    cannot_access_non_static_member_without_accessing_thru_an_instance,
    is_not_a_variable,
    struct_initializer_does_not_initialize_field,
    reinitialized_struct_member,
    initialized_here,
    does_not_have_a_default_value_so_an_initial_value_is_needed,
    cannot_take_a_mutable_reference_to_immutable_value_of_type,
    cannot_take_a_mutable_address_of_immutable_value_of_type,
    cannot_borrow_temporary_value,
    cannot_take_address_of_temporary_value,
    cannot_assign_to_temporary_value,
    cannot_negate_value_of_unsigned_type,
    for_wrapping_negation_subtract_from_zero_instead,
    did_you_mean_to_borrow,
    did_you_mean_to_take_the_address,
    cannot_dereference_value_of_type,
    void_pointers_cannot_be_dereferenced,
    add_an_explicit_cast_to,
    dividing_by_zero,
    not_yet_implemented_in_a_runtime_context,
    expression_always_evaluates_to,
    right_hand_side_is_never_evaluated,
    cannot_return_a_reference_to_a_local_variable,
    closures_cannot_capture_runtime_variables_yet,
    for_loop_never_terminates_since_condition_is_always_true,
    suspicious_assignment_in_condition,
    result_of_expression_is_unused,
    expression_has_no_side_effects,
    condition_is_always_false_so_loop_body_never_executes,
    if_condition_always_evaluates_to,
    for_conditional_compilation_use_if_compt,
    if_body_will_always_execute,
    if_body_will_never_execute,
    write_this_as_a_reference_type,
    iterable_value_is_of_type,
    top_level_mut_on_struct_member_is_ignored_since_instance_mutability_determines_it,
    ignoring_return_value_of_non_discardable_function,
    declared_here_as_non_discardable,
    should_be_declared_discarable,
    should_be_declared_non_discardable,
    did_you_mean_to_use_dot_dot,
    todo_here,
    todo_here_colon,
    panicked_at_compt,
    panicked_at_compt_colon,
    is_declared_mut_but_is_never_mutated,
    remove_unneeded_mut_qualifier,
    cannot_find_main_function,
    declare_a_main_function_in_the_top_level_namespace,
    pass_lib_to_build_as_a_library,
    did_you_mean_to_cast,
    cannot_use_wildcard_for,
    has_no_corresponding_scope,
    cannot_use_variable,
    top_level_mut_in_a_deftypes_type_is_ignored,
    mut_has_no_effect_on_a_reference_type,
    did_you_mean_colon_no_replace, // for when the span is not the misspelled name itself
    codegen_does_not_yet_support,
    only_bodiless_extern_c_functions_can_be_variadic,
    c_abi_functions_cannot_pass_arrays_by_value,
    c_abi_functions_cannot_pass_variants_by_value,
    pass_a_pointer_instead,
    extern_c_functions_cannot_be_generic,
    export_c_functions_cannot_be_generic,
    export_a_non_generic_wrapper_for_each_type_instead,
    pass_a_pointer_to_the_first_element_instead,
    compt_values_cannot_be_of_a_type_that_needs_destruction,
    union_members_cannot_be_of_a_type_that_needs_destruction,
    cannot_try_at_compt,
    only_an_opt_or_res_can_be_tried,
    trying_an_opt_requires_the_function_to_return_an_opt,
    trying_a_res_requires_the_function_to_return_a_res,
    cannot_try_in_a_closure_without_an_explicit_return_type,
    // ---------- subject to change ----------
    expected_main_have_no_parameters,
    expected_main_to_return_i32_or_nothing,
    // ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

    count, // this must be last,

};
enum class diag_type : uint8_t { error, warning, note, help };

struct DiagnosticNoOtherInfo {};

struct DiagnosticIdentifierAfterMessage {
    IdSlice<SymbolId> sid_slice;
};

struct DiagnosticIdentifierBeforeMessage {
    IdSlice<SymbolId> sid_slice;
};

struct DiagnosticIdentifierBeforeMessageAndTypeAfter {
    IdSlice<SymbolId> sid_slice;
    TypeId tid;
};

struct DiagnosticTypeBeforeMessageAndSymbolAfter {
    SymbolId sid;
    TypeId tid;
};

struct DiagnosticTypeBeforeMessageAndContractAfter {
    TypeId tid;
    DefId contract_did;
};

struct DiagnosticSymbolBeforeMessage {
    SymbolId sid;
};

struct DiagnosticSymbolAfterMessage {
    SymbolId sid;
};

struct DiagnosticSymbolAfterMessageNoQuotes {
    SymbolId sid;
};

struct DiagnosticTypeAfterMessage {
    TypeId tid;
};

struct DiagnosticCanonicalTypeAfterMessage {
    TypeId tid;
};

struct DiagnosticTypeAsMentionedAfterMessage {
    TypeId tid;
};

struct DiagnosticTypeAfterMessageAsMentioned {
    TypeId tid;
};

struct DiagnosticTypeBeforeMessage {
    TypeId tid;
};

struct DiagnosticTypeToType {
    TypeId from;
    TypeId to;
};

struct DiagnosticTypeAndType {
    TypeId lhs_tid;
    TypeId rhs_tid;
};

struct DiagnosticTypeAndTypeForBinaryOp {
    TypeId lhs_tid;
    TypeId rhs_tid;
    binary_op op;
};

struct DiagnosticSymButGotSym {
    SymbolId leading;
    SymbolId sid1;
    SymbolId sid2;
    bool callable{false};
};

struct DiagnosticComptStackOverflow {
    SymbolId function_sid;
};

struct DiagnosticIdxOutOfBounds {
    SymbolId idx_sid;
    SymbolId length_sid;
};

struct DiagnosticStructMemberSymBeforeMsg {
    SymbolId mem_sid;
};

struct DiagnosticStructDoesNotDefineBlankForContract {
    SymbolId struct_name;
    SymbolId func_name;
    DefId contract_did;
    bool is_struct = true;
};

struct DiagnosticContractFnExpectedButGotNumParams {
    SymbolId contract_fn_name;
    SymbolId expected_sid;
    SymbolId got_sid;
};

struct DiagnosticContractFnExpectedRetTyButGot {
    SymbolId contract_fn_name;
    TypeId expected_return_tid;
    TypeId got_return_tid;
};

struct DiagnosticTyButGot {
    TypeId expected_tid;
    TypeId got_tid;
};

struct DiagnosticVariantInitExpectedButGotNumArgs {
    SymbolId variant_field_name;
    SymbolId expected_sid;
    SymbolId got_sid;
};

struct DiagnosticGenArgsExpectedButGotNumArgs {
    SymbolId name;
    SymbolId expected_sid;
    SymbolId got_sid;
};

struct DiagnosticSymbolBeforeAndAfterMessage {
    SymbolId before_sid;
    SymbolId after_sid;
};

struct DiagnosticCustomComptDiag {
    SymbolId sid;
};

struct DiagnosticAssocTypeConflict {
    SymbolId name;
    TypeId first_tid;
    TypeId got_tid;
};

struct DiagnosticContractFnParamExpectedTyButGot {
    TypeId expected_tid;
    TypeId got_tid;
    HirSize arg_index;
};

using DiagnosticMessageValue = std::variant<
    DiagnosticNoOtherInfo, DiagnosticIdentifierAfterMessage, DiagnosticSymbolAfterMessage,
    DiagnosticSymbolAfterMessageNoQuotes, DiagnosticIdentifierBeforeMessage,
    DiagnosticTypeAfterMessage, DiagnosticSymbolBeforeMessage, DiagnosticTypeToType,
    DiagnosticTypeAndType, DiagnosticTypeAndTypeForBinaryOp,
    DiagnosticIdentifierBeforeMessageAndTypeAfter, DiagnosticSymButGotSym,
    DiagnosticComptStackOverflow, DiagnosticIdxOutOfBounds, DiagnosticStructMemberSymBeforeMsg,
    DiagnosticStructDoesNotDefineBlankForContract, DiagnosticContractFnExpectedButGotNumParams,
    DiagnosticContractFnExpectedRetTyButGot, DiagnosticVariantInitExpectedButGotNumArgs,
    DiagnosticSymbolBeforeAndAfterMessage, DiagnosticTypeBeforeMessage,
    DiagnosticGenArgsExpectedButGotNumArgs, DiagnosticTypeBeforeMessageAndSymbolAfter,
    DiagnosticTyButGot, DiagnosticCustomComptDiag, DiagnosticTypeBeforeMessageAndContractAfter,
    DiagnosticContractFnParamExpectedTyButGot, DiagnosticTypeAfterMessageAsMentioned,
    DiagnosticCanonicalTypeAfterMessage, DiagnosticAssocTypeConflict>;

struct DiagnosticImportStack {
    IdSlice<FileId> files;
};

struct DiagnosticInfoNoPreview {};

struct DiagnosticDontDisplayFile {};

struct DiagnosticSubCode {
    diag_code sub_code;
};

using DiagnosticInfoValue
    = std::variant<DiagnosticNoOtherInfo, DiagnosticImportStack, DiagnosticTypeToType,
                   DiagnosticSubCode, DiagnosticInfoNoPreview, DiagnosticDontDisplayFile>;

struct Diagnostic : NodeWithVariantValue<Diagnostic> {

    using id_type = DiagnosticId;
    using value_type = DiagnosticInfoValue;
    DiagnosticMessageValue message_value = DiagnosticNoOtherInfo{};
    DiagnosticInfoValue value = DiagnosticNoOtherInfo{};
    Span span;
    OptId<DiagnosticId> next{};
    OptId<DiagnosticId> prev{};
    diag_code code;
    diag_type type;
    void print(Context& context, bool print_file) const;
    Diagnostic(Span span, enum diag_code code, enum diag_type type,
               OptId<DiagnosticId> next = OptId<DiagnosticId>{})
        : value(DiagnosticNoOtherInfo{}), span(span), next(next), code(code), type(type) {}
    Diagnostic(Span span, enum diag_code code, enum diag_type type, DiagnosticInfoValue value,
               OptId<DiagnosticId> next = OptId<DiagnosticId>{})
        : value(value), span(span), next(next), code(code), type(type) {}
    Diagnostic(Span span, enum diag_code code, enum diag_type type,
               DiagnosticMessageValue message_value, DiagnosticInfoValue value,
               OptId<DiagnosticId> next = OptId<DiagnosticId>{})
        : message_value(message_value), value(value), span(span), next(next), code(code),
          type(type) {}
    void set_next(DiagnosticId next) { this->next = next; }
    void set_prev(DiagnosticId prev) { this->prev = prev; }
    [[nodiscard]] std::string message_string(Context& ctx) const;
    [[nodiscard]] static const char* message_for_code(enum diag_code c);

  private:
    [[nodiscard]] bool has_complex_message() const;
    void build_complex_message(Context& ctx, std::string& message_str) const;
    [[nodiscard]] static const char* name_for_type(enum diag_type t);
    [[nodiscard]] static const char* accent_color_for_type(enum diag_type t);
    void print_info_value(Context& context, HirSize min_width, bool more_than_one_line) const;
    void print_multiline(Context& context, bool print_file) const;
    void print_line(const auto& printable) const;
    void print_line_with_number(HirSize line, const auto& printable) const;
    [[nodiscard]] std::string line(int min_width) const;
    [[nodiscard]] std::string diag(int min_width) const;
    [[nodiscard]] std::string line_with_number(HirSize line, int min_width) const;
    [[nodiscard]] static int width(HirSize line);
};

struct DiagRange {
    OptId<DiagnosticId> first;
    OptId<DiagnosticId> last;
};

/// helper class that makes linking chains of diagnostics easier by internally tracking the previous
/// diagnostic
class DiagLinker {
    Context& ctx;
    OptId<DiagnosticId> first;
    OptId<DiagnosticId> prev;

  public:
    [[nodiscard]] DiagLinker(Context& ctx) : ctx{ctx} {}
    DiagLinker& link(DiagnosticId d);
    void link(OptId<DiagnosticId> d);
    void link(DiagRange range);
    OptId<DiagnosticId> last_in_chain() const;
    OptId<DiagnosticId> first_in_chain() const;
    DiagRange range() const;
};

/// hashes the diagnostic chain starting at a DiagnosticId
class DiagnosticHasher {
    Context& context;

  public:
    explicit DiagnosticHasher(Context& context) : context(context) {}
    size_t operator()(DiagnosticId did) const;
};

/// structurally compares the diagnostic chains starting at two DiagnosticIds
class DiagnosticComparator {
    Context& context;

  public:
    explicit DiagnosticComparator(Context& context) : context(context) {}
    bool operator()(DiagnosticId did1, DiagnosticId did2) const;
};

} // namespace hir

#endif
