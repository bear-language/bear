//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_DIAGNOSTICS_ERROR_CODES_H
#define COMPILER_DIAGNOSTICS_ERROR_CODES_H

#include "compiler/token.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum error_diag_type {
    DIAG_TYPE_ERROR = 0,
    DIAG_TYPE_NOTE,
    DIAG_TYPE_WARNING,
    DIAG_TYPE_HELP,
} error_diag_type_e;
/**
 * predefined set of errors, these have associated diagnostics with
 * the functions in this header
 */
typedef enum error_code {
    ERR_NONE = 0,
    ERR_EXPECTED_TOKEN,
    ERR_EXPECTED_IDENTIFER,
    ERR_EXPECTED_LITERAL,
    ERR_EXPECTED_PARAMETER_IDENTIFIER,
    ERR_EXPECTED_VARIABLE_NAME,
    ERR_EXPECTED_TYPE,
    ERR_EXPECTED_EXPRESSION,
    ERR_EXPECTED_STATEMENT,
    ERR_INCOMPLETE_VAR_DECLARATION,
    ERR_EXPECT_GENERIC_OPENER,
    ERR_EXPECTED_BASE_TYPE_IN_GENERIC,
    ERR_REDUNDANT_MUT,
    ERR_MUT_CANNOT_BIND_TO_ARRAYS,
    ERR_SLICE_MUT_GOES_BEFORE_BRACKETS,
    ERR_EXPECTED_DECLARTION,
    ERR_EXPECTED_DELIM_IN_MODULE_DECL,
    ERR_INVALID_MODULE_NAME,
    NOTE_EXTRANEOUS_SEMICOLON,
    ERR_EXTRANEOUS_VISIBILITY_MODIFIER,
    ERR_BODY_MUST_BE_WRAPPED_IN_BRACES,
    ERR_MISMATCHED_RPAREN,
    ERR_MISSING_CLOSING_RPAREN,
    ERR_REDUNDANT_COMPT_QUALIFIER,
    ERR_INVALID_GENERIC_PARAMETER,
    ERR_EXPECTED_FN_OR_MT,
    ERR_TOO_MANY_QUALIFICATIONS_ON_FUNCTION,
    ERR_EXPECTED_ASSIGNMENT,
    ERR_INVALID_PATTERN,
    ERR_MUT_QUALIFIER_ON_NON_MT,
    ERR_QUALIFICATION_ON_NON_MT_FN_DECL,
    ERR_NON_TOP_LEVEL_IMPORT_STATEMENT,
    ERR_RETURN_TYPE_ARROW_NOT_ALLOWED_HERE,
    HELP_REPLACE_WITH_EQ_ARROW,
    NOTE_DID_YOU_MEAN_MT,
    ERR_MULTILEVEL_REF,
    ERR_OVERSIZED_INTEGER_LITERAL,
    NOTE_EXPECTED_FN_PROTOTPE_WITHOUT_BODY,
    ERR_EXPECTED_FN_BODY,
    HELP_REMOVE,
    HELP_REMOVE_SEMICOLON_TO_YIELD_EXPRESSION_VALUE,
    WARN_TOP_LEVEL_USE_CAN_POLLUTE_THE_GLOBAL_NAMESPACE,
    GENERIC_PARAMETERS_CANNOT_BE_EMPTY,
    ERR_DEFAULTED_GENERIC_PARAMETERS_MUST_BE_LAST,
    GENERIC_ARGS_CANNOT_BE_EMPTY,
    USE_DIRECTIVES_NOT_ALLOWED_IN_STRUCT_BODIES,
    USE_IS_ALLOWED_AT_MODULE_LEVEL_AND_INSIDE_FUNCTIONS,
    ERR_SCOPE_RES_IS_NOT_A_RANGE_OPERATOR,
    HELP_USE_ELLIPSE_FOR_AN_EXCLUSIVE_RANGE,
    HELP_USE_ELLIPSE_EQ_FOR_AN_INCLUSIVE_RANGE,
    ERR_VARIADIC_MUST_BE_LAST_PARAMETER,
    ERR_ONLY_FUNCTIONS_ARE_ALLOWED_IN_EXPORT_BLOCKS,
    ERR_ONLY_FUNCTIONS_AND_VARIABLES_ARE_ALLOWED_IN_EXTERN_BLOCKS,
    ERR_EXTERN_VARIABLES_CANNOT_HAVE_INITIALIZERS,
    ERR_FN_PTR_MUT_GOES_BEFORE_STAR,
    ERR_REF_MUT_GOES_AFTER_AMPER,

    ERR__COUNT
} error_code_e;

/**
 * compiler error containing the token causing the error w/ its built in meta-data (line & col
 * number) as well as an error message
 *
 * the error message should just explain the error while the final terminal output should be built
 * from both the token's data as well as the error message
 */
typedef struct {
    token_t* start_tkn; // view into a tkn whose resources are externally managed
    token_t* end_tkn;
    error_code_e error_code; // correspond to a type of compilation error
    // corresponds to the type of an expected token, should be NONE by default
    token_type_e expected_token_type;
} compiler_error_t;

// getting the error message for a given error_code_e
const char* error_message_for_code(error_code_e error_code);

// getting if the error is really a note for a given error_code_e
bool is_non_error_diagnostic(error_code_e error_code);

// gets the diagnostic type for a given code
error_diag_type_e error_diagnostic_type(error_code_e error_code);

/**
 * gives addition context for appropriate compiler_error_t's
 * this is safe to call on any compiler_error_t, regardless of its error_code
 * primary use is to get this kind of string:
 * Expected token: ->
 * *                **
 * first string /// this function gives this string
 */
const char* error_message_context_for(const compiler_error_t* error);

#ifdef __cplusplus
}
#endif

#endif
