//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "compiler/hir/diagnostic.hpp"
#include "compiler/hir/context.hpp"
#include "compiler/hir/indexing.hpp"
#include "compiler/hir/type.hpp"
#include "utils/ansi_codes.h"
#include "llvm/ADT/Hashing.h"
#include <algorithm>
#include <iostream>
#include <sstream>
#include <utility>
#include <variant>

namespace hir {

void Diagnostic::print(Context& context, bool print_file) const {
    print_multiline(context, print_file && !span.is_generated());
}

const char* Diagnostic::message_for_code(enum diag_code c) {
    switch (c) {
    case diag_code::count:
        break;
    case diag_code::redefined_symbol_colon:
        return "redefined symbol:";
    case diag_code::previous_def_here:
        return "previous definition here";
    case diag_code::no_matching_struct_for_method:
        return "no matching struct for method declaration";
    case diag_code::capitalized_mod:
        return "capitalized module name";
    case diag_code::lowercase_structure:
        return "lowercase structure name";
    case diag_code::invalid_extern_lang:
        return "unkown extern ABI:";
    case diag_code::imported_file_dne:
        return "imported file does not exist";
    case diag_code::import_path_is_colon:
        return "import path is:";
    case diag_code::imports_are_solved_before_other_declarations:
        return "imports are resolved before all other declarations, so only literals, builtins, "
               "and "
               "intrinsics like `std..target..OS` can be used here";
    case diag_code::cyclical_import:
        return "cyclical file import detected";
    case diag_code::empty_variant:
        return "empty variant not permitted";
    case diag_code::empty_union:
        return "empty union not permitted";
    case diag_code::circular_definition_origin:
        return "circular definition origin here";
    case diag_code::circular_definition_layout_cannot_be_resolved:
        return "circular definition; layout cannot be resolved";
    case diag_code::circular_definition_passes_thru:
        return "circular definition passes through this definition";
    case diag_code::cannot_resolve_value_at_compt:
        return "cannot resolve value at compile-time";
    case diag_code::cannot_convert_type:
        return "type conversion not possible";
    case diag_code::cannot_resolve_at_compt:
        return "cannot resolve expression at compile-time";
    case diag_code::must_initialize_global_variable:
        return "global variables must be initialized";
    case diag_code::compt_variable_should_be_immutable:
        return "compt variables must be immutable";
    case diag_code::cannot_init_with_non_compt_value:
        return "initializer must be a compile-time constant";
    case diag_code::declared_here_without_compt:
        return "declared here without 'compt' specifier";
    case diag_code::is_not_a_compile_time_constant:
        return "is not a compile-time constant";
    case diag_code::use_of_undeclared_identifier:
        return "use of undeclared identifier";
    case diag_code::not_declared_in_this_scope:
        return "not declared in this scope";
    case diag_code::replace_with:
        return "replace with";
    case diag_code::remove:
        return "remove";
    case diag_code::add:
        return "add";
    case diag_code::invalid_alignas:
        return "invalid alignas alignment width provided";
    case diag_code::alignas_expr_must_be_a_valid_uint_lit:
        return "alignment must be an unsigned integer literal that is a power of 2 and <= 128.\n"
               "      Specified alignments incompatible with your system's architecture will "
               "default\n"
               "      to their standard values. Consult your architecture and LLVM documentation "
               "for\n"
               "      more details.";
    case diag_code::multiple_alignas_on_one_def:
        return "duplicate `alignas` modifiers on one declaration is malformed";
    case diag_code::redundant_compt_qualifier:
        return "redundant `compt` qualifier";
    case diag_code::redundant_static_qualifier:
        return "redundant `static` qualifier";
    case diag_code::compt_generic_structs_not_possible:
        return "compt generic struct initialization is not yet availible";
    case diag_code::this_feature_is_planned:
        return "this feature is planned";
    case diag_code::not_a_struct:
        return "not a struct";
    case diag_code::declared_here:
        return "declared here";
    case diag_code::struct_field_not_initialized:
        return "struct field not initialized";
    case diag_code::struct_fields_not_initialized:
        return "struct fields not initialized";
    case diag_code::cannot_convert_expression_to_type:
        return "cannot convert expression to type";
    case diag_code::field_initializer_does_not_match_field:
        return "field initializer does not match field";
    case diag_code::too_many_initializers_given_for_struct_init:
        return "too many fields provided in initializer for struct";
    case diag_code::compt_values_cannot_be_moved:
        return "compile-time values cannot be moved";
    case diag_code::var_cannot_be_part_of_a_scoped_identifier:
        return "`var` cannot be part of a scoped identifier";
    case diag_code::cannot_convert_value_of_type:
        return "cannot convert value of type";
    case diag_code::cannot_mutate_compt_const:
        return "cannot mutate compile-time constant";
    case diag_code::cannot_cast_expr_to_type:
        return "cannot cast expression to type";
    case diag_code::guaranteed_narrowing_of_compt_value:
        return "guaranteed narrowing of compile-time expression with value";
    case diag_code::invalid_operand_for_binary_expression:
        return "invalid operand(s) for binary expression";
    case diag_code::type_is_not_resolvable_at_compt:
        return "type is not resolvable at compile-time";
    case diag_code::is_declared_hid:
        return "is declared `hid`";
    case diag_code::a_compt_variable_should_be_explicitly_initialized:
        return "should be explicitly initialized since it is a `compt` variable";
    case diag_code::all_runtime_glob_and_mem_vars_need_compt_init:
        return "all run-time global and member variable initializers must be compile-time "
               "constants";
    case diag_code::incompatible_types_for_binary_expression:
        return "incompatible types for binary expression:";
    case diag_code::incompatible_types_for_binary_operator_colon:
        return "incompatible types for binary operator:";
    case diag_code::dividing_by_zero_at_compt_is_illegal:
        return "dividing by zero at compile-time is illegal";
    case diag_code::integer_overflow_at_compt_is_illegal_for_signed_type:
        return "integer overflow at compile-time is illegal for signed type";
    case diag_code::shift_amount_out_of_range_at_compt_is_illegal_for_type:
        return "shift amount is negative or not less than the bit width of its type";
    case diag_code::invalid_cast:
        return "invalid cast";
    case diag_code::in_generic_instantiation_requested_here:
        return "in generic instantiation requested here";
    case diag_code::parentheses_should_be_used_for_chained_casts:
        return "parentheses should be used for chained casts";
    case diag_code::use_of_undeclared_mod:
        return "use of undeclared module";
    case diag_code::operator_not_viable_at_compt:
        return "operator is not viable at compile-time";
    case diag_code::immutable_value_is_not_assignable:
        return "immutable value is not assignable";
    case diag_code::value_is_not_contextually_convertible_to:
        return "value is not contextually convertible to";
    case diag_code::invalid_operand_for_unary_expression:
        return "invalid operand for unary expression";
    case diag_code::mismatched_types_in_list_literal:
        return "mismatched types in list literal";
    case diag_code::is_of_type:
        return "is of type";
    case diag_code::value_is_of_type:
        return "value is of type";
    case diag_code::compt_array_init_is_too_large:
        return "compile-time array initializer cannot be larger than 64 MB";
    case diag_code::cannot_repeat_value_of_non_copyable_type:
        return "cannot repeat a value of non-copyable type";
    case diag_code::array_cannot_have_size_zero:
        return "array cannot have a size of zero";
    case diag_code::cannot_infer_type_of_expression_at_compt:
        return "cannot infer type of expression at compile-time";
    case diag_code::static_assertion_failed:
        return "static assertion failed";
    case diag_code::value_not_a_struct:
        return "value does not correspond to a struct";
    case diag_code::value_does_not_refer_to_a_member:
        return "value does not refer to a member variable or method";
    case diag_code::id_does_not_name_a_member_variable_of:
        return "identifer does not name a member variable of";
    case diag_code::id_names_a_non_mem_thru_dot_for:
        return "identifer names a non-member varirable through the `.` operator for";
    case diag_code::scoped_identifer_not_allowed_here:
        return "scoped identifer not allowed here";
    case diag_code::condition_is_false:
        return "condition is false";
    case diag_code::compt_mut_methods_are_not_permitted:
        return "compile-time `mut` methods are not permitted";
    case diag_code::compt_expression_functions_can_only_act_on_immut_vals:
        return "compile-time expression functions can only act on immutable values";
    case diag_code::compt_function_does_not_yield_a_pure_expr:
        return "compile-time function does not yield a pure expression";
    case diag_code::declare_using_pure_expression_syntax_replacing_body_with:
        return "declare using pure expression syntax, replacing the body with: ";
    case diag_code::invalid_binary_operator:
        return "invalid binary operator";
    case diag_code::compt_expressions_do_not_have_addrs_so_no_ptrs:
        return "compile-time expressions do not have addresses, so dereferencing to a member is "
               "not possible";
    case diag_code::value_is_not_a_pointer:
        return "value is not a pointer";
    case diag_code::expected_a_fn_ptr_type:
        return "expected a function pointer type, but got";
    case diag_code::id_does_not_name_a_method_of:
        return "identifer does not name a method of";
    case diag_code::value_is_not_callable:
        return "value is not callable";
    case diag_code::not_a_function:
        return "not a function";
    case diag_code::expected:
        return "expected";
    case diag_code::only_message_value_is_meaningful:
        return "";
    case diag_code::compt_vars_should_not_be_move_initialized:
        return "compile-time variables should not be move-initialized";
    case diag_code::compile_time_constant_cannot_be_moved:
        return "compile-time constant value cannot be moved";
    case diag_code::value_is_a_compile_time_constant:
        return "value is a compile-time constant";
    case diag_code::called_here:
        return "called here";
    case diag_code::pointers_are_not_assignable_at_compt:
        return "pointers are not assignable at compile-time";
    case diag_code::compt_values_cannot_be_mut_borrowed:
        return "compile-time values cannot be mutably borrowed";
    case diag_code::cannot_evaluate_non_pure_expr_fn_at_compt:
        return "cannot evaluate non-pure expression function at compile-time";
    case diag_code::cannot_access_a_member_value:
        return "cannot access a member value";
    case diag_code::tried_to_call_property:
        return "tried to call property";
    case diag_code::value_is_a_compt_list_holding_type:
        return "value is a compile-time list holding type";
    case diag_code::value_is_a_struct_of_type:
        return "value is a struct of type";
    case diag_code::should_have_explicit_type:
        return "should have an explicit type";
    case diag_code::non_compt_function_params_must_have_explicit_types:
        return "non-compt function parameters must have explicit types";
    case diag_code::type_deduction_not_legal_here:
        return "type deduction is not legal here";
    case diag_code::use_a_generic_function_parameter_and_specify_it_as_a_type:
        return "use a generic function parameter and use it as this parameter's type";
    case diag_code::function_signature_does_not_match_contract:
        return "function signature does not match contract's function";
    case diag_code::not_a_contract:
        return "not a contract";
    case diag_code::invalid_contract:
        return "invalid contract";
    case diag_code::has_return_type_but_contracts_function_does_not:
        return "has a return type but contract's function does not";
    case diag_code::does_not_have_return_type_but_contracts_function_does:
        return "does not have a return type but contract's function does";
    case diag_code::declared_in_contract_here:
        return "declared in contract here";
    case diag_code::does_not_name_associated_type:
        return "does not name associated type";
    case diag_code::associated_type_first_deduced_here_as:
        return "first deduced here as";
    case diag_code::associated_type_deduced_as:
        return "deduced as";
    case diag_code::associated_type_named_here_as:
        return "named here as";
    case diag_code::does_not_satisfy_requires_clause_of:
        return "does not satisfy the requires clause of";
    case diag_code::requires_clause_is_false:
        return "requires clause is false";
    case diag_code::is_unavailable_since_its_requires_clause_is_false:
        return "is unavailable since its requires clause is false";
    case diag_code::invalid_return_type:
        return "invalid return type";
    case diag_code::return_type_must_be_an_explicit_type:
        return "return type must be an explicit type";
    case diag_code::replace_occurences_of_var_with_an_explicit_type:
        return "replace occurences of `var` with an explicit type";
    case diag_code::immutable_reference_to_mut_value_is_malformed:
        return "immutable reference to mutable value type is malformed as written";
    case diag_code::redundant_mut_reference_to_mut_value:
        return "redundant mutable reference to mutable value type";
    case diag_code::already_has_contract:
        return "already has contract";
    case diag_code::cannot_opt_out_of_contracts_here:
        return "contracts can only be opted out of in a struct's `has` clause or a contract impl";
    case diag_code::first_satisfied_here:
        return "first satisfied here";
    case diag_code::defined_in_this_contract_impl:
        return "defined in this contract implementation block";
    case diag_code::contracts_cannot_be_implemented_for_reference_types:
        return "contracts cannot be implemented for reference types";
    case diag_code::destruct_can_only_be_implemented_for_structs_and_variants:
        return "`Destruct` can only be implemented for structs and variants";
    case diag_code::should_be_declared_compt:
        return "should be declared `compt`";
    case diag_code::should_not_be_declared_compt:
        return "should not be declared `compt`";
    case diag_code::too_many_initializers_for_union:
        return "too many field initializers for union";
    case diag_code::union_initializers_must_only_set_one_field:
        return "union initializers must only set one field";
    case diag_code::too_few_inits_for_union:
        return "too few field initializers for union";
    case diag_code::does_not_name_a_field_of_union:
        return "field initializer does not name a field of union";
    case diag_code::compt_union_does_not_hold_field:
        return "compile-time union does not hold field";
    case diag_code::compt_union_holds_field:
        return "compile-time union holds field";
    case diag_code::raw_use_of_variant_field:
        return "raw use of variant field";
    case diag_code::variant_fields_cannot_be_used_as_types_outside_of_a_variant:
        return "variant fields cannot be used as types outside of their parent variant";
    case diag_code::invalid_variant_init_for_field:
        return "invalid variant initializer for field";
    case diag_code::not_a_variant:
        return "not a variant";
    case diag_code::cannot_use_is_for_non_variant_values:
        return "cannot use `is` for non-variant values";
    case diag_code::value_does_not_name_a_valid_pattern:
        return "value does not name a valid pattern";
    case diag_code::not_a_variant_field:
        return "not a variant field";
    case diag_code::implicit_variant_field_must_have_one_member:
        return "`implicit` variant fields must have exactly one member";
    case diag_code::identifer_does_not_name_a_valid_pattern:
        return "identifier does not name a valid pattern";
    case diag_code::is_not_a_variation_of_variant:
        return "is not a variation of variant";
    case diag_code::is_a_field_of_variant:
        return "is a field of variant";
    case diag_code::variant_decomposition_not_allowed_here:
        return "variant decomposition not allowed here";
    case diag_code::invalid_pattern:
        return "invalid pattern";
    case diag_code::else_match_branch_should_come_last:
        return "fallback `else` match branch should come last";
    case diag_code::duplicate_else_match_branch:
        return "dupliate `else` match branch";
    case diag_code::duplicate_match_pattern:
        return "duplicate match pattern";
    case diag_code::match_expression_is_not_exhaustive:
        return "match expression is not exhaustive";
    case diag_code::does_not_consider:
        return "does not consider";
    case diag_code::match_expression_may_not_be_exhaustive:
        return "match expression may not be exhaustive";
    case diag_code::add_an_else_branch:
        return "add an else branch";
    case diag_code::too_many_decompositions_for_variant:
        return "too many decompositions for variant";
    case diag_code::cannot_match_type_for_decomposed_variant_from:
        return "cannot match type for decomposed variant from";
    case diag_code::cannot_decompose_multiple_variants_on_the_same_match_arm:
        return "cannot decompose multiple variants on the same match arm";
    case diag_code::does_not_take_generic_arguments:
        return "does not take generic arguments";
    case diag_code::is_not_generic:
        return "is not generic";
    case diag_code::gen_arg_expected_a_value_expression_not_a_type:
        return "generic argument expected a value expression, not a type";
    case diag_code::should_a_compt_value_of_type:
        return "should be a compile-time value of type";
    case diag_code::does_not_have_contract:
        return "does not have contract";
    case diag_code::gen_arg_expected_a_type_not_a_value_expression:
        return "generic argument expected a type, not a value expression";
    case diag_code::generic_argument_expected_value_of_type:
        return "generic argument expected value of type";
    case diag_code::in_generic_instantiated_here:
        return "in generic instantiation requested here";
    case diag_code::raw_use_of_generic_type:
        return "raw use of generic type";
    case diag_code::no_generic_args_provided_for:
        return "no generic args provided for";
    case diag_code::pack_param_must_have_a_tuple_type:
        return "a pack parameter must have a tuple type";
    case diag_code::pack_params_are_not_allowed_in_prototypes_or_c_functions:
        return "pack parameters are not allowed in prototypes or C functions";
    case diag_code::pack_expansion_is_only_allowed_as_a_function_argument:
        return "pack expansion is only allowed as a function argument";
    case diag_code::cannot_expand_value_of_type:
        return "cannot expand a value of type";
    case diag_code::only_tuples_and_structs_can_be_expanded:
        return "only tuples and structs can be expanded";
    case diag_code::cannot_expand_a_struct_with_a_destructor:
        return "cannot expand a struct with a destructor, since its fields cannot be moved out";
    case diag_code::cannot_expand_an_empty_temporary:
        return "cannot expand an empty temporary";
    case diag_code::mut_has_no_effect_on_a_tuple_member:
        return "`mut` has no effect on a tuple member; a tuple's members are mutable only when the "
               "tuple is";
    case diag_code::has_value_generic_params_which_struct_apply_generic_cannot_apply:
        return "has value generic parameters, which `struct_apply_generic` cannot apply";
    case diag_code::has_a_member_count_not_a_multiple_of_the_generic_param_count_of:
        return "has a member count that is not a multiple of the generic parameter count of";
    case diag_code::param_binding_generic_expected_type:
        return "parameter binding a generic expected type";
    case diag_code::arg_does_not_match_bound_generic:
        return "argument does not match the generic argument it binds";
    case diag_code::use_of_undeclared_type:
        return "use of undeclared type";
    case diag_code::declared_here_without_necessary_contracts:
        return "declared here without necessary contracts";
    case diag_code::generic_parameter_variable_must_be_immutable:
        return "generic parameter variable must be immutable since it is a compile-time constant";
    case diag_code::invalid_type_for_generic_paramter:
        return "invalid type for generic parameter";
    case diag_code::raw_use_of_generic_function:
        return "raw use of generic function";
    case diag_code::out_of_line_scoped_member_functions_not_allowed_for_generic_structs:
        return "out-of-line scoped member functions not allowed for generic structs";
    case diag_code::instead_take_the_generic_struct_as_a_first_argument:
        return "instead, take the generic struct as the first argument in your function";
    case diag_code::declared_here_as_generic:
        return "declared here as generic";
    case diag_code::static_assertion_failed_colon:
        return "static assertion failed:";
    case diag_code::in_generic_instantiation_of_type:
        return "in generic instantiation of type";
    case diag_code::cannot_infer_type_for_initializer:
        return "cannot infer type for initializer";
    case diag_code::explicitly_specify_the_type_by_providing_its_name_before_the_braces:
        return "explicitly specify the type by providing its name before the braces";
    case diag_code::circular_generic_instantiation:
        return "circular generic instantiation";
    case diag_code::too_many_generic_instantiations:
        return "too many generic instantiations of";
    case diag_code::free_function_taking_zero_arguments_called_as_method:
        return "free function taking zero arguments called as method";
    case diag_code::declared_here_as_constrained_generic_parameter:
        return "declared here as constrained generic parameter";
    case diag_code::declared_here_as_compt_fn_pointer:
        return "declared here as a compile-time function pointer";
    case diag_code::cannot_use_definition_with_a_generic_parent:
        return "cannot use definition with a generic parent since `use` would leave the parents "
               "unspecialized";
    case diag_code::use_a_deftype_to_create_a_simpler_type_alias_for_a_specialized_generic_type:
        return "use a `deftype` statement to create a simpler type alias for a specialized generic "
               "type";
    case diag_code::deftypes_take_the_form_of:
        return "`deftype` statements take the form of `deftype NewType = Previous..Type`";
    case diag_code::invalid_operands_for_binary_expression:
        return "invalid operands for binary expression";
    case diag_code::cannot_assign_compt_value_to_mutable_ref_type:
        return "cannot assign compile-time constant value to mutable reference type";
    case diag_code::cannot_assign_compt_value_to_mutable_slice_type:
        return "cannot assign compile-time constant value to mutable slice type";
    case diag_code::compt_declarations_should_not_be_ref_type:
        return "compile-time constant declaration should not be of reference type";
    case diag_code::should_not_be_declared_hid:
        return "should not be declared `hid`";
    case diag_code::matching_on_floats_may_cause_unintended_behavior:
        return "matching on floating point values may cause unintended behavior due to limited "
               "precision";
    case diag_code::pattern_can_never_match_matched_value:
        return "pattern can never match matched value";
    case diag_code::matched_value_is_of_type:
        return "matched value is of type";
    case diag_code::pattern_is_of_type:
        return "pattern is of type";
    case diag_code::existing_pattern_of_same_value_here:
        return "existing pattern of same value here";
    case diag_code::overlapping_range_patern:
        return "overlapping range pattern";
    case diag_code::existing_pattern_with_overlapping_range_here:
        return "existing pattern with overlapping range here";
    case diag_code::pattern_exceeds_range_of_matched_type:
        return "pattern exceeds the range of the matched value's type";
    case diag_code::empty_range_pattern:
        return "range pattern is empty and can never match";
    case diag_code::overlapping_pattern:
        return "overlapping pattern";
    case diag_code::variadic_type_not_allowed_here:
        return "variadic type not allowed here";
    case diag_code::variadic_types_are_only_allowed_in_the_last_paramter_of_a_function:
        return "variadic types are only allowed in the declaration of the last parameter of a "
               "function";
    case diag_code::invalid_escape_sequence:
        return "invalid escape sequence";
    case diag_code::oversized_escape_sequence:
        return "oversized escape sequence";
    case diag_code::cannot_deduce_generic_paramters_for_function:
        return "cannot deduce generic paramters for function";
    case diag_code::cannot_deduce_generic_parameters_for_struct:
        return "cannot deduce generic parameters for struct";
    case diag_code::cannot_deduce_generic_parameters_for_variant:
        return "cannot deduce generic parameters for variant";
    case diag_code::takes_no_arguments:
        return "takes no arguments";
    case diag_code::does_not_have_contract_default_so_an_initial_value_is_needed:
        return "does not have contract `Default` so an initial value is needed";
    case diag_code::reference_does_not_have_an_explicit_initializer:
        return "reference does not have an explicit initializer";
    case diag_code::function_may_not_return_a_value_in_all_control_flow_paths:
        return "function reaches end of execution without a return statement, so it may not return "
               "a value in all control flow paths";
    case diag_code::match_branch_block_does_not_yield_a_value:
        return "match branch block does not yield a value";
    case diag_code::end_block_with_a_yield_statement:
        return "end block with a yield statement";
    case diag_code::end_function_body_with_a_return_statement:
        return "end function with a return statement";
    case diag_code::function_has_return_type:
        return "function has return type";
    case diag_code::code_is_unreachable_following_a_block_terminating_statement:
        return "code is unreachable following a block-terminating statement";
    case diag_code::block_terminating_statement_here:
        return "block-terminating statement here";
    case diag_code::function_expected_return_value:
        return "function expected return value";
    case diag_code::compt_vars_are_implicitly_static:
        return "`compt` variables are implicitly `static`";
    case diag_code::aligning_a_compt_variable_does_nothing:
        return "aligning a compt variable does nothing";
    case diag_code::alignas_value_should_be_a_power_of_2:
        return "`alignas` value should be a power of 2";
    case diag_code::redundant_maybe_zero_sized_qualifier:
        return "redundant `maybe_zero_sized` qualifier";
    case diag_code::maybe_zero_sized_only_applies_to_struct_members:
        return "`maybe_zero_sized` only applies to non-static struct members";
    case diag_code::function_does_not_return_a_value:
        return "function does not return a value";
    case diag_code::break_statement_outside_of_loop:
        return "break statement used outside of loop";
    case diag_code::continue_statement_outside_of_loop:
        return "continue statement used outside of loop";
    case diag_code::break_statement_inside_of_loop_header:
        return "break statement cannot be used inside of a loop's condition or update";
    case diag_code::continue_statement_inside_of_loop_header:
        return "continue statement cannot be used inside of a loop's condition or update";
    case diag_code::break_statement_inside_of_compt_for:
        return "break statement cannot be used inside of a `for compt` body";
    case diag_code::continue_statement_inside_of_compt_for:
        return "continue statement cannot be used inside of a `for compt` body";
    case diag_code::value_is_not_iterable:
        return "value is not iterable";
    case diag_code::for_compt_iterates_over_compt_lists_strs_and_ranges:
        return "`for compt` iterates over compt lists, strs, and ranges";
    case diag_code::for_in_iterates_over_iterators_arrays_slices_strs_and_ranges:
        return "`for` iterates over `Iterator`s, `Iter`/`IterMut`/`IntoIter` types, arrays, "
               "slices, strs, and ranges";
    case diag_code::write_the_range_directly_in_the_for_statement:
        return "write the range directly in the `for` statement";
    case diag_code::maximum_compt_for_iterations_exceeded:
        return "maximum number of `for compt` iterations exceeded, the limit is";
    case diag_code::use_of_moved_value:
        return "use of moved value";
    case diag_code::value_moved_here:
        return "value moved here";
    case diag_code::cannot_move_out_of_a_member_or_element_of_non_copyable_type:
        return "cannot move out of a member or element of non-copyable type";
    case diag_code::cannot_move_out_of_a_dereferenced_value_of_non_copyable_type:
        return "cannot move out of a dereferenced value of non-copyable type";
    case diag_code::cannot_move_out_of_a_static_variable_of_non_copyable_type:
        return "cannot move out of a static variable of non-copyable type";
    case diag_code::value_declared_outside_of_loop_is_moved_inside_of_loop:
        return "value declared outside of loop is moved inside of loop";
    case diag_code::cannot_explicitly_call_destruct:
        return "cannot explicitly call `destruct`";
    case diag_code::use_drop_to_destruct_a_value_early:
        return "use `drop(...)` to destruct a value early";
    case diag_code::struct_indexing_requires_a_constant_u32_value:
        return "struct indexing requires a constant u32 value";
    case diag_code::requested_struct_member:
        return "requested struct member";
    case diag_code::is_not_a_type:
        return "is not a type";
    case diag_code::is_never_used:
        return "is never used";
    case diag_code::this_diag_has_been_reemitted_due_to_criticality:
        return "this diagnostic has been re-emitted due to criticality";
    case diag_code::empty_block_does_nothing:
        return "empty block does nothing";
    case diag_code::value_is_not_indexable:
        return "value is not indexable";
    case diag_code::value_is_not_sliceable:
        return "value cannot be sliced";
    case diag_code::slice_range_starts_after_it_ends:
        return "slice range starts after it ends";
    case diag_code::cannot_dereference_pointer_at_compile_time:
        return "cannot dereference pointer at compile time";
    case diag_code::cannot_access_non_static_member_without_accessing_thru_an_instance:
        return "cannot access non-static member without accessing through an instance";
    case diag_code::is_not_a_variable:
        return "is not a variable";
    case diag_code::struct_initializer_does_not_initialize_field:
        return "struct initializer does not initialize field";
    case diag_code::reinitialized_struct_member:
        return "reinitialzed struct member";
    case diag_code::initialized_here:
        return "initialized here";
    case diag_code::does_not_have_a_default_value_so_an_initial_value_is_needed:
        return "does not have a default value so an initial value is needed";
    case diag_code::cannot_take_a_mutable_reference_to_immutable_value_of_type:
        return "cannot take a mutable reference to immutable value of type";
    case diag_code::cannot_take_a_mutable_address_of_immutable_value_of_type:
        return "cannot take a mutable address of immutable value of type";
    case diag_code::cannot_borrow_temporary_value:
        return "cannot borrow temporary value";
    case diag_code::cannot_assign_to_temporary_value:
        return "cannot assign to temporary value";
    case diag_code::cannot_negate_value_of_unsigned_type:
        return "cannot negate value of unsigned type";
    case diag_code::for_wrapping_negation_subtract_from_zero_instead:
        return "for wrapping negation, subtract from zero instead";
    case diag_code::cannot_take_address_of_temporary_value:
        return "cannot take address of temporary value";
    case diag_code::did_you_mean_to_borrow:
        return "did you mean to borrow?";
    case diag_code::did_you_mean_to_take_the_address:
        return "did you mean to take the address?";
    case diag_code::cannot_dereference_value_of_type:
        return "cannot dereference value of type";
    case diag_code::void_pointers_cannot_be_dereferenced:
        return "void pointers cannot be dereferenced";
    case diag_code::add_an_explicit_cast_to:
        return "add an explicit cast to";
    case diag_code::dividing_by_zero:
        return "dividing by zero";
    case diag_code::not_yet_implemented_in_a_runtime_context:
        return "not yet implemented in a runtime context";
    case diag_code::expression_always_evaluates_to:
        return "expression always evaluates to";
    case diag_code::right_hand_side_is_never_evaluated:
        return "right-hand side is never evaluated";
    case diag_code::cannot_return_a_reference_to_a_local_variable:
        return "cannot return a reference to a local variable";
    case diag_code::closures_cannot_capture_runtime_variables_yet:
        return "closures cannot capture runtime variables yet";
    case diag_code::for_loop_never_terminates_since_condition_is_always_true:
        return "for loop never terminates since condition is always true";
    case diag_code::suspicious_assignment_in_condition:
        return "suspicious assignment in condition";
    case diag_code::result_of_expression_is_unused:
        return "result of expression is unused";
    case diag_code::expression_has_no_side_effects:
        return "expression has no side effects";
    case diag_code::condition_is_always_false_so_loop_body_never_executes:
        return "condition is always false so loop body never executes";
    case diag_code::if_condition_always_evaluates_to:
        return "if condition always evaluates to";
    case diag_code::for_conditional_compilation_use_if_compt:
        return "for conditional compilation, use `if compt`";
    case diag_code::if_body_will_always_execute:
        return "if body will always execute";
    case diag_code::if_body_will_never_execute:
        return "if body will never execute";
    case diag_code::write_this_as_a_reference_type:
        return "write this as a reference type";
    case diag_code::iterable_value_is_of_type:
        return "iterable value is of type";
    case diag_code::should_have_explicit_type_since_it_has_no_initializer:
        return "should have an explicit type since it has no explicit initializer indicating its "
               "type";
    case diag_code::
        top_level_mut_on_struct_member_is_ignored_since_instance_mutability_determines_it:
        return "top-level mut on struct member is ignored since each instance determines member "
               "mutability";
    case diag_code::ignoring_return_value_of_non_discardable_function:
        return "ignoring return value of non discardable function";
    case diag_code::declared_here_as_non_discardable:
        return "declared here as non-discardable since return type is annotated with `->`, not "
               "`~>`";
    case diag_code::should_be_declared_discarable:
        return "should be declared with `~>` (discardable return value)";
    case diag_code::should_be_declared_non_discardable:
        return "should be declared with `->` (non-discardable return value)";
    case diag_code::did_you_mean_to_use_dot_dot:
        return "did you mean to use `..`?";
    case diag_code::todo_here:
        return "unresolved todo here";
    case diag_code::todo_here_colon:
        return "unresolved todo here:";
    case diag_code::panicked_at_compt:
        return "panicked during compile-time evaluation";
    case diag_code::panicked_at_compt_colon:
        return "panicked during compile-time evaluation:";
    case diag_code::is_declared_mut_but_is_never_mutated:
        return "is declared `mut` but is never mutated";
    case diag_code::remove_unneeded_mut_qualifier:
        return "remove unneeded `mut` qualifier";
    case diag_code::cannot_find_main_function:
        return "cannot find `main` function";
    case diag_code::declare_a_main_function_in_the_top_level_namespace:
        return "declare a `main()` function in the top level namespace";
    case diag_code::pass_lib_to_build_as_a_library:
        return "pass `--lib` to build as a library";
    case diag_code::did_you_mean_to_cast:
        return "did you mean to cast?";
    case diag_code::raw_use_of_generic_contract:
        return "raw use of generic contract";
    case diag_code::cannot_use_wildcard_for:
        return "cannot `use` wildcard `*` for";
    case diag_code::has_no_corresponding_scope:
        return "has no corresponding scope";
    case diag_code::cannot_use_variable:
        return "cannot `use` variable";
    case diag_code::top_level_mut_in_a_deftypes_type_is_ignored:
        return "top-level `mut` in a deftype's type is ignored";
    case diag_code::mut_has_no_effect_on_a_reference_type:
        return "`mut` has no effect on a reference type";
    case diag_code::did_you_mean_colon:
    case diag_code::did_you_mean_colon_no_replace:
        return "did you mean:";
    case diag_code::codegen_does_not_yet_support:
        return "codegen does not yet support";
    case diag_code::only_bodiless_extern_c_functions_can_be_variadic:
        return "only bodiless `extern C` functions can be variadic";
    case diag_code::c_abi_functions_cannot_pass_arrays_by_value:
        return "C ABI functions cannot pass arrays by value";
    case diag_code::c_abi_functions_cannot_pass_variants_by_value:
        return "C ABI functions cannot pass variants by value";
    case diag_code::pass_a_pointer_instead:
        return "pass a pointer instead";
    case diag_code::extern_c_functions_cannot_be_generic:
        return "`extern C` functions cannot be generic";
    case diag_code::export_c_functions_cannot_be_generic:
        return "`export C` functions cannot be generic";
    case diag_code::export_a_non_generic_wrapper_for_each_type_instead:
        return "export a non-generic wrapper for each type instead";
    case diag_code::pass_a_pointer_to_the_first_element_instead:
        return "pass a pointer to the first element instead";
    case diag_code::compt_values_cannot_be_of_a_type_that_needs_destruction:
        return "compt values cannot be of a type that needs destruction";
    case diag_code::union_members_cannot_be_of_a_type_that_needs_destruction:
        return "union members cannot be of a type that needs destruction";
    case diag_code::expected_main_have_no_parameters:
        return "expected main to have no parameters or a single `[&]str` parameter";
    case diag_code::expected_main_to_return_i32_or_nothing:
        return "expected main to have return type `i32` or nothing";
    case diag_code::nothing:
        return "";
    case diag_code::not_a_member_variable:
        return "not a member variable";
    case diag_code::cannot_try_at_compt:
        return "cannot `try` at compile-time";
    case diag_code::only_an_opt_or_res_can_be_tried:
        return "`try` can only apply to an `Opt` or a `Res`";
    case diag_code::trying_an_opt_requires_the_function_to_return_an_opt:
        return "`try` on an `Opt` without `or_return` requires the function to return an `Opt`";
    case diag_code::trying_a_res_requires_the_function_to_return_a_res:
        return "`try` on a `Res` without `or_return` requires the function to return a `Res`";
    case diag_code::cannot_try_in_a_closure_without_an_explicit_return_type:
        return "cannot `try` in a closure without an explicit return type";
    }

    std::unreachable();
    return "";
}

const char* Diagnostic::name_for_type(enum diag_type t) {
    switch (t) {
    case diag_type::error:
        return "error";
    case diag_type::warning:
        return "warning";
    case diag_type::note:
        return "note";
    case diag_type::help:
        return "help";
    }
    return "diagnostic";
}
const char* Diagnostic::accent_color_for_type(enum diag_type t) {
    switch (t) {
    case diag_type::error:
        return ansi_bold_red();
    case diag_type::warning:
        return ansi_bold_yellow();
    case diag_type::note:
        return ansi_bold_cyan();
    case diag_type::help:
        return ansi_bold_green();
    }
    return "";
}

void Diagnostic::print_line(const auto& printable) const {
    std::cout << "  " << std::setw(width(span.line)) << "" << "  | " << printable << '\n';
}

void Diagnostic::print_line_with_number(HirSize line, const auto& printable) const {
    std::cout << "  " << line << "  | " << printable << '\n';
}

std::string Diagnostic::line(int min_width) const {
    std::stringstream ss;
    ss << "  " << std::setw(std::max(min_width, width(span.line))) << "" << "  | ";
    return ss.str();
}

std::string Diagnostic::diag(int min_width) const {
    std::stringstream ss;
    ss << "  " << std::setw(std::max(min_width, width(span.line))) << "" << "  \\";
    return ss.str();
}

std::string Diagnostic::line_with_number(HirSize line, int min_width) const {
    std::stringstream ss;
    ss << "  " << std::setw(std::max(min_width, width(span.line))) << line << "  | ";
    return ss.str();
}

int Diagnostic::width(HirSize line) {
    int w = 1;
    while (line >= 10) {
        line /= 10;
        ++w;
    }
    return w;
}

void Diagnostic::print_info_value(Context& context, HirSize min_width,
                                  bool more_than_one_line) const {

    auto import_stack_helper = [&](IdSlice<FileId> files) {
        auto stream_trace = [&](FileId id, int idx) {
            const char* lore = (idx == 0) ? "[!]   cycle origin: " : "|--> which imports: ";
            const char* clr = (idx == 0) ? ansi_bold_cyan() : "";
            return std::stringstream{} << clr << lore << ansi_bold_reset() << context.file_name(id)
                                       << ansi_reset();
        };
        int idx = 0;
        std::cout << '\n';
        for (auto fid = IdIdx<FileId>{files.begin().raw() + 1}; fid != files.end(); ++fid) {
            print_line(stream_trace(context.file_id(fid), idx).str());
            idx++;
        }
        print_line(stream_trace(context.file_id(files.first()), idx).str());
    };

    auto arrow_helper = [this, min_width, more_than_one_line]() {
        if (more_than_one_line) {
            std::cout << '\n'
                      << line(static_cast<int>(min_width)) << ansi_bold_reset() << "--> "
                      << ansi_reset();
        }
    };

    const auto vs = Ovld{
        [&](DiagnosticNoOtherInfo) { std::cout << '\n'; },
        [&](DiagnosticTypeToType t) {
            arrow_helper();
            std::cout << accent_color_for_type(type) << "cannot convert value of type `"
                      << type_to_string_with_akas(context, t.from) << "` to `"
                      << type_to_string_with_akas(context, t.to) << '`' << ansi_reset() << '\n';
        },
        [&](DiagnosticImportStack import_stack) { import_stack_helper(import_stack.files); },
        [&](DiagnosticSubCode sc) {
            arrow_helper();
            std::cout << accent_color_for_type(type) << message_for_code(sc.sub_code)
                      << ansi_reset() << '\n';
        },
        [](DiagnosticInfoNoPreview) {},
        [](DiagnosticDontDisplayFile) { std::cout << '\n'; },
    };
    this->visit(vs);
    if (!holds<DiagnosticNoOtherInfo>() && !context.compact_diagnostics_enabled()) {
        std::cout << line(static_cast<int>(min_width))
                  << '\n'; // extra line for readibility for stacked diags
    }
}

void Diagnostic::print_multiline(Context& context, bool print_file) const {
    const char* file_name = span.is_generated() ? "" : context.file_name(span.file_id);
    auto adjusted_line = span.line + 1;
    auto adjusted_col = span.col + 1;
    const char* accent_color = accent_color_for_type(type);
    std::string complex_message_str{};
    if (has_complex_message()) {
        build_complex_message(context, complex_message_str);
    }
    const char* message
        = has_complex_message() ? complex_message_str.c_str() : message_for_code(code);
    print_file = print_file && !this->holds<DiagnosticInfoNoPreview>()
                 && !this->holds<DiagnosticDontDisplayFile>(); // no preview means file location
                                                               // is irrelvant
    if (context.compact_diagnostics_enabled()) {
        if (print_file) {
            printf("%s%s:%u:%u: ", ansi_bold_reset(), file_name, adjusted_line, adjusted_col);
        }
        printf("%s%s: %s%s%s\n", accent_color, name_for_type(type), ansi_bold_reset(), message,
               ansi_reset());
    } else {
        printf("%s%s: %s%s \n", accent_color, name_for_type(type), ansi_bold_reset(), message);
        if (print_file) {
            printf(" --> %s:%u:%u %s\n", file_name, adjusted_line, adjusted_col, ansi_reset());
        }
    }

    // if it's help, don't reshow the src buffer!, also if it's generated or NoInfo don't show!
    if ((type == diag_type::help && this->holds<DiagnosticNoOtherInfo>())
        || this->holds<DiagnosticInfoNoPreview>() || this->span.is_generated()) {
        return;
    }

    const char* span_start = span.as_sv(context).data();
    const char* span_end = span_start + span.len;

    const char* src_buf_span_start = span_start; // start here before adjusting
    size_t src_buf_span_len = span.len;
    const auto* const src_buf = context.ast(span.file_id).src();
    const char* src_buf_start = src_buf->data;

    if (src_buf_span_start > src_buf_start + src_buf->src_len) {
        assert(false && "some span was most likely provided for the wrong file");
        return; // definitely malformed
    }

    // find start of src
    while (src_buf_span_start > src_buf_start && *src_buf_span_start != '\n') {
        --src_buf_span_start;
        ++src_buf_span_len;
    }
    // as to not having a leading newline
    if (src_buf_span_start[0] == '\n') {
        ++src_buf_span_start;
    }

    // as to not have a trailing newline
    if (src_buf_span_start[src_buf_span_len - 1] == '\n') {
        assert(src_buf_span_len != 0);
        --src_buf_span_len;
    }

    // end (keep bumping end till newline or end of buffer)
    while (src_buf_span_start[src_buf_span_len] != '\0'
           && src_buf_span_start[src_buf_span_len] != '\n') {
        ++src_buf_span_len;
    }

    // find max line (for line number sidebar width purposes)
    HirSize max_line = adjusted_line; // start here
    for (size_t i = 0; i < src_buf_span_len; i++) {
        if (src_buf_span_start[i] == '\n') {
            ++max_line;
        }
    }

    // max line width in terms of characters in the line number string
    const int min_width = width(max_line);

    // print body now
    static constexpr size_t BUF_DEF_SIZE = 2048;
    std::string buf;
    buf.reserve(BUF_DEF_SIZE);
    std::string_view full_src_span{src_buf_span_start, src_buf_span_len};

    HirSize curr_line = adjusted_line; // start here
    bool do_line_num = true;
    bool do_faux_line = false;
    static constexpr HirSize MAX_LINE_LEN = 100;

    // for tracking elipsing out:

    const HirSize starting_line = curr_line;
    static constexpr HirSize MAX_LINES_BEFORE_ELLIPSING = 8;

    HirSize curr_len = 0;

    HirSize issue_len = 0;
    bool has_faux_lines = false;

    if (!context.compact_diagnostics_enabled()) {
        std::cout << line(min_width) << '\n';
    }

    for (HirSize i = 0; i < full_src_span.size(); i++) {

        auto maybe_accent_color = [&] {
            // if in span
            if (full_src_span.data() + i >= span_start && full_src_span.data() + i < span_end) {
                return accent_color;
            }
            return "";
        };

        // no line num
        auto line_without_num
            = [&] -> std::string { return ansi_reset() + line(min_width) + maybe_accent_color(); };
        // w line num
        auto line_with = [&](HirSize line_num) -> std::string {
            return ansi_reset() + line_with_number(line_num, min_width) + maybe_accent_color();
        };

        const char c = full_src_span[i];

        // handle need to line num
        if (do_line_num) {
            buf += line_with(curr_line);
            do_line_num = false;
        }
        if (c == '\n') {
            do_line_num = true;
            curr_len = 0;
            ++curr_line;
        } else if (curr_len >= MAX_LINE_LEN - 1) {
            do_faux_line = true;
            has_faux_lines = true;
            curr_len = 0;
            ++curr_line;
        }

        // start colored span
        if (full_src_span.data() + i == span_start) {
            buf += accent_color;
            issue_len = curr_len;
        } else if (full_src_span.data() + i == span_end) {
            buf += ansi_reset();
        }

        buf += c;

        if (do_faux_line) {
            // make a full word before line break;
            std::string tmp;
            tmp.reserve(MAX_LINE_LEN);
            while (!buf.empty() && buf.at(buf.size() - 1) != ' ') {
                const char c = buf.at(buf.size() - 1);
                buf.pop_back();
                tmp.push_back(c);
            }
            buf += '\n';
            buf += line_without_num();
            buf += "        "; // 8 spaces
            for (auto iter = tmp.rbegin(); iter != tmp.rend(); iter++) {
                buf += (*iter);
            }
            do_faux_line = false;
        }

        bool single_line_done
            = !has_faux_lines && (adjusted_line == max_line) && (i == full_src_span.size() - 1);
        if (single_line_done) {
            if (c != '\n') {
                buf += '\n';
            }
            buf += line_without_num();
            for (HirSize k = 0; k < issue_len; k++) {
                buf += ' ';
            }
            buf += accent_color;
            for (HirSize k = 0; k <= span.len - 1; k++) {
                buf += '^';
            }
        }

        ++curr_len;
        if (curr_line - starting_line == MAX_LINES_BEFORE_ELLIPSING) {
            buf += line_without_num();
            buf += ansi_bold_reset();
            buf += "...";
            buf += ansi_reset();
            break;
        }
    }
    buf += ansi_reset();

    std::cout << buf;

    // if only one line
    if (curr_line == adjusted_line) {
        if (issue_len > MAX_LINE_LEN - 40) {
            std::string pre_info_buf;
            pre_info_buf.reserve(MAX_LINE_LEN);
            for (HirSize i = 0; i < issue_len; i++) {
                pre_info_buf += ' ';
            }
            std::cout << '\n' << line(min_width) << pre_info_buf;
        } else {
            std::cout << ' ';
        }

        print_info_value(context, min_width, false); // more than one line
    } else {
        std::cout << '\n' << line(min_width);
        print_info_value(context, min_width, true); // more than one line
    }
}

bool Diagnostic::has_complex_message() const {
    return !std::holds_alternative<DiagnosticNoOtherInfo>(message_value);
}

[[nodiscard]] std::string Diagnostic::message_string(Context& ctx) const {
    std::string msg_str{};
    if (has_complex_message()) {
        build_complex_message(ctx, msg_str);
    } else {
        msg_str = message_for_code(code);
    }
    return msg_str;
}

void Diagnostic::build_complex_message(Context& ctx, std::string& str) const {
    str.reserve(128); // decent size

    auto type_helper_color = [&ctx, &str](TypeId tid, const char* color) {
        if (contains_deftype(ctx, tid)) {
            str += ansi_bold_reset();
            str += '`';
            str += color;
            str += type_to_string_as_mentioned(ctx, tid);
            str += ansi_bold_reset();
            str += '`';
            str += " aka ";
        }
        str += '`';
        str += color;
        str += type_to_string(ctx, tid);
        str += ansi_bold_reset();
        str += '`';
    };

    auto type_helper_color_as_mentioned = [&ctx, &str](TypeId tid, const char* color) {
        const bool has_deftype = contains_deftype(ctx, tid);
        if (has_deftype) {
            str += ansi_bold_reset();
            str += '`';
            str += color;
            str += type_to_string_as_mentioned(ctx, tid);
            str += ansi_bold_reset();
            str += '`';
        }
        if (!TypeTransformer<TypeContainsVar>{ctx}(tid)) {
            if (has_deftype) {
                str += " aka ";
            }
            str += '`';
            str += color;
            str += type_to_string(ctx, tid);
            str += ansi_bold_reset();
            str += '`';
        }
    };

    auto type_helper_canonical_color = [&ctx, &str](TypeId tid, const char* color) {
        str += ansi_bold_reset();
        str += '`';
        str += color;
        if (TypeTransformer<TypeContainsVar>{ctx}(tid)) {
            str += type_to_string_as_mentioned(ctx, tid);
        } else {
            str += type_to_string(ctx, tid);
        }
        str += ansi_bold_reset();
        str += '`';
    };

    auto type_helper = [this, &type_helper_color](TypeId tid) {
        type_helper_color(tid, accent_color_for_type(type));
    };

    auto type_helper_as_mentioned = [this, &type_helper_color_as_mentioned](TypeId tid) {
        type_helper_color_as_mentioned(tid, accent_color_for_type(type));
    };

    auto sid_helper = [this, &ctx, &str](SymbolId sid) {
        str += '`';
        str += accent_color_for_type(type);
        str += ctx.symbol(sid);
        str += ansi_bold_reset();
        str += '`';
    };

    auto contract_helper = [this, &ctx, &str](DefId contract_did) {
        str += '`';
        str += accent_color_for_type(type);
        str += ctx.symbol(ctx.def(contract_did).name);
        if (const auto maybe_gen_args = ctx.generic_args_for_def(contract_did)) {
            str += gen_args_to_str(ctx, maybe_gen_args.as_id(), contract_did);
        }
        str += ansi_bold_reset();
        str += '`';
    };

    auto plural_helper
        = [&ctx](SymbolId d) -> const char* { return (ctx.symbol_id<"1">() == d) ? "" : "s"; };

    auto vs = Ovld{[](DiagnosticNoOtherInfo) {},
                   [&](DiagnosticIdentifierAfterMessage d) {
                       str += message_for_code(code);
                       str += " `";
                       str += accent_color_for_type(type);
                       for (auto sidx = d.sid_slice.begin(); sidx != d.sid_slice.end(); sidx++) {
                           str += ctx.symbol_id_to_cstr(ctx.symbol_id(sidx));
                           if (sidx != d.sid_slice.last_elem()) {
                               str += "..";
                           }
                       }
                       str += ansi_bold_reset();
                       str += '`';
                   },
                   [&](DiagnosticTypeAfterMessage d) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper(d.tid);
                   },
                   [&](DiagnosticTypeAfterMessageAsMentioned d) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper_as_mentioned(d.tid);
                   },
                   [&](DiagnosticCanonicalTypeAfterMessage d) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper_canonical_color(d.tid, accent_color_for_type(type));
                   },

                   [&](DiagnosticIdentifierBeforeMessage d) {
                       str += '`';
                       str += accent_color_for_type(type);
                       for (auto sidx = d.sid_slice.begin(); sidx != d.sid_slice.end(); sidx++) {
                           str += ctx.symbol_id_to_cstr(ctx.symbol_id(sidx));
                           if (sidx != d.sid_slice.last_elem()) {
                               str += "..";
                           }
                       }
                       str += ansi_bold_reset();
                       str += "` ";
                       str += message_for_code(code);
                   },
                   [&](DiagnosticIdentifierBeforeMessageAndTypeAfter d) {
                       str += '`';
                       str += accent_color_for_type(type);
                       for (auto sidx = d.sid_slice.begin(); sidx != d.sid_slice.end(); sidx++) {
                           str += ctx.symbol_id_to_cstr(ctx.symbol_id(sidx));
                           if (sidx != d.sid_slice.last_elem()) {
                               str += "..";
                           }
                       }
                       str += ansi_bold_reset();
                       str += "` ";
                       str += message_for_code(code);
                       str += ' ';
                       type_helper(d.tid);
                   },
                   [&](DiagnosticSymbolAfterMessage d) {
                       str += message_for_code(code);
                       str += " `";
                       str += accent_color_for_type(type);
                       str += ctx.symbol_id_to_cstr(d.sid);
                       str += ansi_bold_reset();
                       str += '`';
                   },
                   [&](DiagnosticCustomComptDiag d) {
                       str += message_for_code(code);
                       str += ansi_bold_reset();
                       str += ctx.symbol_id_to_cstr(d.sid);
                   },
                   [&](DiagnosticSymbolBeforeMessage d) {
                       str += '`';
                       str += accent_color_for_type(type);
                       str += ctx.symbol_id_to_cstr(d.sid);
                       str += ansi_bold_reset();
                       str += "` ";
                       str += message_for_code(code);
                   },
                   [&](DiagnosticSymbolAfterMessageNoQuotes d) {
                       str += message_for_code(code);
                       str += ' ';
                       str += ctx.symbol_id_to_cstr(d.sid);
                   },
                   [&](DiagnosticTypeToType t) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper(t.from);
                       str += " to ";
                       type_helper(t.to);
                       str += ansi_reset();
                   },
                   [&](DiagnosticTypeAndType t) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper(t.lhs_tid);
                       str += " and ";
                       type_helper(t.rhs_tid);
                       str += ansi_reset();
                   },
                   [&](DiagnosticTypeAndTypeForBinaryOp t) {
                       str += message_for_code(code);
                       str += ' ';
                       type_helper(t.lhs_tid);
                       str += " and ";
                       type_helper(t.rhs_tid);
                       str += " for binary operator ";
                       str += '`';
                       str += accent_color_for_type(type);
                       str += binary_op_to_cstr(t.op);
                       str += ansi_bold_reset();
                       str += '`';
                       str += ansi_reset();
                   },
                   [&](DiagnosticSymButGotSym d) {
                       str += d.callable ? "callable `" : "function `";
                       str += accent_color_for_type(type);
                       str += ctx.symbol_id_to_cstr(d.leading);
                       str += ansi_bold_reset();
                       str += "` ";
                       str += message_for_code(code);
                       str += ' ';
                       str += ansi_bold_green();
                       str += ctx.symbol_id_to_cstr(d.sid1);
                       str += ansi_bold_reset();
                       str += " arguments but got ";
                       str += accent_color_for_type(type);
                       str += ctx.symbol_id_to_cstr(d.sid2);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticComptStackOverflow d) {
                       str += "maximum call stack size exceeded when calling function `";
                       str += accent_color_for_type(type);
                       str += ctx.symbol_id_to_cstr(d.function_sid);
                       str += ansi_bold_reset();
                       str += "` ";
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticIdxOutOfBounds d) {
                       str += "index with value ";
                       str += accent_color_for_type(type);
                       str += ctx.symbol(d.idx_sid);
                       str += ansi_bold_reset();
                       str += " is out of bounds for ordered value with length ";
                       str += ansi_bold_cyan();
                       str += ctx.symbol_id_to_cstr(d.length_sid);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticStructMemberSymBeforeMsg d) {
                       str += "struct member `";
                       str += accent_color_for_type(type);
                       str += ctx.symbol(d.mem_sid);
                       str += ansi_bold_reset();
                       str += "` ";
                       str += message_for_code(code);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticStructDoesNotDefineBlankForContract d) {
                       str += d.is_struct ? "struct " : "type ";
                       sid_helper(d.struct_name);
                       str += " does not provide function ";
                       sid_helper(d.func_name);
                       str += " for contract ";
                       contract_helper(d.contract_did);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticContractFnExpectedButGotNumParams d) {
                       str += "contract function ";
                       sid_helper(d.contract_fn_name);
                       str += " expected ";
                       str += ansi_bold_green();
                       str += ctx.symbol_id_to_cstr(d.expected_sid);
                       str += ansi_bold_reset();
                       str += " parameter";
                       str += plural_helper(d.expected_sid);
                       str += " but got ";
                       str += ansi_bold_red();
                       str += ctx.symbol_id_to_cstr(d.got_sid);
                       str += ansi_bold_reset();
                       str += " parameter";
                       str += plural_helper(d.got_sid);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticVariantInitExpectedButGotNumArgs d) {
                       str += "variant initializer for ";
                       sid_helper(d.variant_field_name);
                       str += " expected ";
                       str += ansi_bold_green();
                       str += ctx.symbol_id_to_cstr(d.expected_sid);
                       str += ansi_bold_reset();
                       str += " argument";
                       str += plural_helper(d.expected_sid);
                       str += " but got ";
                       str += ansi_bold_red();
                       str += ctx.symbol_id_to_cstr(d.got_sid);
                       str += ansi_bold_reset();
                       str += " argument";
                       str += plural_helper(d.got_sid);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticGenArgsExpectedButGotNumArgs d) {
                       str += "generic arguments for ";
                       sid_helper(d.name);
                       str += " expected ";
                       str += ansi_bold_green();
                       str += ctx.symbol_id_to_cstr(d.expected_sid);
                       str += ansi_bold_reset();
                       str += " argument";
                       str += plural_helper(d.expected_sid);
                       str += " but got ";
                       str += ansi_bold_red();
                       str += ctx.symbol_id_to_cstr(d.got_sid);
                       str += ansi_bold_reset();
                       str += " argument";
                       str += plural_helper(d.got_sid);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticContractFnExpectedRetTyButGot d) {
                       str += "contract function ";
                       sid_helper(d.contract_fn_name);
                       str += " expected return type ";
                       str += ansi_bold_green();
                       type_helper_canonical_color(d.expected_return_tid, ansi_bold_green());
                       str += ansi_bold_reset();
                       str += " but got ";
                       str += ansi_bold_red();
                       type_helper_color(d.got_return_tid, ansi_bold_red());
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticTyButGot d) {
                       str += message_for_code(code);
                       str += ' ';
                       str += ansi_bold_green();
                       type_helper_color(d.expected_tid, ansi_bold_green());
                       str += ansi_bold_reset();
                       str += " but got ";
                       str += ansi_bold_red();
                       type_helper_color(d.got_tid, ansi_bold_red());
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticSymbolBeforeAndAfterMessage d) {
                       sid_helper(d.before_sid);
                       str += ' ';
                       str += message_for_code(code);
                       str += ' ';
                       sid_helper(d.after_sid);
                   },
                   [&](DiagnosticTypeBeforeMessageAndSymbolAfter d) {
                       type_helper(d.tid);
                       str += ' ';
                       str += message_for_code(code);
                       str += ' ';
                       sid_helper(d.sid);
                   },
                   [&](DiagnosticTypeBeforeMessageAndContractAfter d) {
                       type_helper(d.tid);
                       str += ' ';
                       str += message_for_code(code);
                       str += ' ';
                       contract_helper(d.contract_did);
                   },
                   [&](DiagnosticContractFnParamExpectedTyButGot d) {
                       str += "contract function expected parameter type ";
                       str += ansi_bold_green();
                       type_helper_color_as_mentioned(d.expected_tid, ansi_bold_green());
                       str += ansi_bold_reset();
                       str += " but got ";
                       str += ansi_bold_red();
                       type_helper_color(d.got_tid, ansi_bold_red());
                       str += " for parameter #";
                       str += accent_color_for_type(type);
                       str += std::to_string(1 + d.arg_index);
                       str += ansi_bold_reset();
                   },
                   [&](DiagnosticTypeBeforeMessage d) {
                       type_helper(d.tid);
                       str += ' ';
                       str += message_for_code(code);
                   },
                   [&](DiagnosticAssocTypeConflict d) {
                       str += "associated type ";
                       sid_helper(d.name);
                       str += " deduced as ";
                       str += ansi_bold_red();
                       type_helper_color(d.got_tid, ansi_bold_red());
                       str += ansi_bold_reset();
                       str += " here, but as ";
                       str += ansi_bold_green();
                       type_helper_color(d.first_tid, ansi_bold_green());
                       str += ansi_bold_reset();
                       str += " earlier";
                   }}; // namespace hir
    visit_exhaustive(vs, message_value);
}

DiagLinker& DiagLinker::link(DiagnosticId d) {
    if (prev.has_value()) {
        ctx.link_diagnostic(prev.as_id(), d);
    }
    prev = d;
    if (first.empty()) {
        first = d;
    }
    return *this;
}

void DiagLinker::link(OptId<DiagnosticId> d) {
    if (prev.has_value() && d.has_value()) {
        ctx.link_diagnostic(prev.as_id(), d.as_id());
    }
    if (d.has_value()) {
        prev = d;
    }
    if (d.has_value() && first.empty()) {
        first = d;
    }
}

void DiagLinker::link(DiagRange range) {
    if (range.first.has_value()) {
        link(range.first.as_id());
    }
    if (range.last.has_value()) {
        prev = range.last.as_id();
    }
}

OptId<DiagnosticId> DiagLinker::last_in_chain() const { return prev; }

OptId<DiagnosticId> DiagLinker::first_in_chain() const { return first; }

DiagRange DiagLinker::range() const { return {first_in_chain(), last_in_chain()}; }

static auto fields(const DiagnosticNoOtherInfo&) { return std::tie(); }
static auto fields(const DiagnosticIdentifierAfterMessage& d) { return std::tie(d.sid_slice); }
static auto fields(const DiagnosticIdentifierBeforeMessage& d) { return std::tie(d.sid_slice); }
static auto fields(const DiagnosticIdentifierBeforeMessageAndTypeAfter& d) {
    return std::tie(d.sid_slice, d.tid);
}
static auto fields(const DiagnosticTypeBeforeMessageAndSymbolAfter& d) {
    return std::tie(d.sid, d.tid);
}
static auto fields(const DiagnosticTypeBeforeMessageAndContractAfter& d) {
    return std::tie(d.tid, d.contract_did);
}
static auto fields(const DiagnosticSymbolBeforeMessage& d) { return std::tie(d.sid); }
static auto fields(const DiagnosticSymbolAfterMessage& d) { return std::tie(d.sid); }
static auto fields(const DiagnosticSymbolAfterMessageNoQuotes& d) { return std::tie(d.sid); }
static auto fields(const DiagnosticTypeAfterMessage& d) { return std::tie(d.tid); }
static auto fields(const DiagnosticTypeAfterMessageAsMentioned& d) { return std::tie(d.tid); }
static auto fields(const DiagnosticCanonicalTypeAfterMessage& d) { return std::tie(d.tid); }
static auto fields(const DiagnosticTypeBeforeMessage& d) { return std::tie(d.tid); }
static auto fields(const DiagnosticTypeToType& d) { return std::tie(d.from, d.to); }
static auto fields(const DiagnosticTypeAndType& d) { return std::tie(d.lhs_tid, d.rhs_tid); }
static auto fields(const DiagnosticTypeAndTypeForBinaryOp& d) {
    return std::tie(d.lhs_tid, d.rhs_tid, d.op);
}
static auto fields(const DiagnosticSymButGotSym& d) {
    return std::tie(d.leading, d.sid1, d.sid2, d.callable);
}
static auto fields(const DiagnosticComptStackOverflow& d) { return std::tie(d.function_sid); }
static auto fields(const DiagnosticIdxOutOfBounds& d) { return std::tie(d.idx_sid, d.length_sid); }
static auto fields(const DiagnosticStructMemberSymBeforeMsg& d) { return std::tie(d.mem_sid); }
static auto fields(const DiagnosticStructDoesNotDefineBlankForContract& d) {
    return std::tie(d.struct_name, d.func_name, d.contract_did, d.is_struct);
}
static auto fields(const DiagnosticContractFnExpectedButGotNumParams& d) {
    return std::tie(d.contract_fn_name, d.expected_sid, d.got_sid);
}
static auto fields(const DiagnosticContractFnExpectedRetTyButGot& d) {
    return std::tie(d.contract_fn_name, d.expected_return_tid, d.got_return_tid);
}
static auto fields(const DiagnosticTyButGot& d) { return std::tie(d.expected_tid, d.got_tid); }
static auto fields(const DiagnosticVariantInitExpectedButGotNumArgs& d) {
    return std::tie(d.variant_field_name, d.expected_sid, d.got_sid);
}
static auto fields(const DiagnosticGenArgsExpectedButGotNumArgs& d) {
    return std::tie(d.name, d.expected_sid, d.got_sid);
}
static auto fields(const DiagnosticSymbolBeforeAndAfterMessage& d) {
    return std::tie(d.before_sid, d.after_sid);
}
static auto fields(const DiagnosticCustomComptDiag& d) { return std::tie(d.sid); }
static auto fields(const DiagnosticContractFnParamExpectedTyButGot& d) {
    return std::tie(d.expected_tid, d.got_tid, d.arg_index);
}
static auto fields(const DiagnosticAssocTypeConflict& d) {
    return std::tie(d.name, d.first_tid, d.got_tid);
}
static auto fields(const DiagnosticImportStack& d) { return std::tie(d.files); }
static auto fields(const DiagnosticInfoNoPreview&) { return std::tie(); }
static auto fields(const DiagnosticDontDisplayFile&) { return std::tie(); }
static auto fields(const DiagnosticSubCode& d) { return std::tie(d.sub_code); }

namespace {

struct DiagFieldOps {
    Context& ctx;

    template <class E>
        requires std::is_enum_v<E> || std::is_integral_v<E>
    [[nodiscard]] size_t hash(E e) const {
        return static_cast<size_t>(e);
    }
    template <IsId I> [[nodiscard]] size_t hash(I id) const { return id.raw(); }
    template <IsId I> [[nodiscard]] size_t hash(OptId<I> id) const {
        return id.has_value() ? id.as_id().raw() + 1 : 0;
    }
    [[nodiscard]] size_t hash(TypeId tid) const { return ctx.type(tid).canonical.raw(); }
    [[nodiscard]] size_t hash(IdSlice<SymbolId> s) const {
        llvm::hash_code h = llvm::hash_value(s.len());
        for (const auto sidx : s) {
            h = llvm::hash_combine(h, ctx.symbol_id(sidx).raw());
        }
        return h;
    }
    [[nodiscard]] size_t hash(IdSlice<FileId> s) const {
        llvm::hash_code h = llvm::hash_value(s.len());
        for (const auto fidx : s) {
            h = llvm::hash_combine(h, ctx.file_id(fidx).raw());
        }
        return h;
    }

    template <class T> [[nodiscard]] bool eq(T a, T b) const { return a == b; }
    template <IsId I> [[nodiscard]] bool eq(OptId<I> a, OptId<I> b) const {
        return hash(a) == hash(b);
    }
    [[nodiscard]] bool eq(TypeId a, TypeId b) const {
        if (!ctx.equivalent_type(a, b)) {
            return false;
        }
        if (!contains_deftype(ctx, a) && !contains_deftype(ctx, b)) {
            return true;
        }
        return type_to_string_as_mentioned(ctx, a) == type_to_string_as_mentioned(ctx, b);
    }
    [[nodiscard]] bool eq(IdSlice<SymbolId> a, IdSlice<SymbolId> b) const {
        if (a.len() != b.len()) {
            return false;
        }
        for (HirSize i = 0; i < a.len(); ++i) {
            if (ctx.symbol_id(a.get(i)) != ctx.symbol_id(b.get(i))) {
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] bool eq(IdSlice<FileId> a, IdSlice<FileId> b) const {
        if (a.len() != b.len()) {
            return false;
        }
        for (HirSize i = 0; i < a.len(); ++i) {
            if (ctx.file_id(a.get(i)) != ctx.file_id(b.get(i))) {
                return false;
            }
        }
        return true;
    }

    template <class... Ts> [[nodiscard]] size_t hash(const std::variant<Ts...>& v) const {
        return std::visit(
            [&](const auto& alt) {
                llvm::hash_code h = llvm::hash_value(v.index());
                std::apply([&](const auto&... f) { ((h = llvm::hash_combine(h, hash(f))), ...); },
                           fields(alt));
                return static_cast<size_t>(h);
            },
            v);
    }
    template <class... Ts>
    [[nodiscard]] bool eq(const std::variant<Ts...>& a, const std::variant<Ts...>& b) const {
        if (a.index() != b.index()) {
            return false;
        }
        return std::visit(
            [&](const auto& alt) {
                const auto& other = std::get<std::decay_t<decltype(alt)>>(b);
                return eq_fields(fields(alt), fields(other),
                                 std::make_index_sequence<
                                     std::tuple_size_v<std::decay_t<decltype(fields(alt))>>>{});
            },
            a);
    }
    template <class Tup, size_t... Is>
    [[nodiscard]] bool eq_fields(const Tup& a, const Tup& b, std::index_sequence<Is...>) const {
        return (eq(std::get<Is>(a), std::get<Is>(b)) && ...);
    }
};

} // namespace

size_t DiagnosticHasher::operator()(DiagnosticId did) const {
    const DiagFieldOps ops{context};
    llvm::hash_code h{0};
    for (OptId<DiagnosticId> curr = did; curr.has_value();
         curr = context.diagnostic(curr.as_id()).next) {
        const Diagnostic& d = context.diagnostic(curr.as_id());
        h = llvm::hash_combine(h, d.span.start, d.span.len, d.span.file_id.raw(), d.code, d.type,
                               ops.hash(d.message_value), ops.hash(d.value));
    }
    return h;
}

bool DiagnosticComparator::operator()(DiagnosticId did1, DiagnosticId did2) const {
    const DiagFieldOps ops{context};
    OptId<DiagnosticId> curr1 = did1;
    OptId<DiagnosticId> curr2 = did2;
    for (; curr1.has_value() && curr2.has_value(); curr1 = context.diagnostic(curr1.as_id()).next,
                                                   curr2 = context.diagnostic(curr2.as_id()).next) {
        const Diagnostic& d1 = context.diagnostic(curr1.as_id());
        const Diagnostic& d2 = context.diagnostic(curr2.as_id());
        if (d1.span.start != d2.span.start || d1.span.len != d2.span.len
            || d1.span.file_id != d2.span.file_id || d1.code != d2.code || d1.type != d2.type
            || !ops.eq(d1.message_value, d2.message_value) || !ops.eq(d1.value, d2.value)) {
            return false;
        }
    }
    return curr1.empty() && curr2.empty();
}

} // namespace hir
