//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_PARSER_PARSE_TYPE
#define COMPILER_PARSER_PARSE_TYPE

#include "compiler/ast/expr.h"
#include "compiler/ast/type.h"
#include "compiler/parser/parse_token_slice.h"
#include "compiler/parser/parser.h"

ast_type_t* parse_type_with_leading_id(parser_t* p, token_ptr_slice_t id_slice);

ast_type_t* parse_type(parser_t* p);

ast_param_t* parse_param(parser_t* p);
/// same as parse_param, but the name may be omitted (variant fields)
ast_param_t* parse_maybe_unnamed_param(parser_t* p);

ast_slice_of_params_t parse_slice_of_fn_params(parser_t* p, token_t** out_variadic);
ast_slice_of_params_t parse_slice_of_params(parser_t* p, token_type_e divider,
                                            token_type_e terminator);
ast_slice_of_params_t parse_slice_of_params_call(parser_t* p, token_type_e divider,
                                                 token_type_e terminator,
                                                 ast_param_t* (*call)(parser_t*));

ast_type_t* parse_type_ref_ptr(parser_t* p);

ast_type_t* parse_type_of(parser_t* p);

ast_type_t* parse_type_anon_struct(parser_t* p);
ast_type_t* parse_type_struct_apply_generic(parser_t* p);

ast_type_t* parse_type_decay(parser_t* p);

ast_type_t* parse_type_fn_ptr_part(parser_t* p);

ast_type_t* parse_type_struct_at(parser_t* p);

ast_type_t* parse_type_arr(parser_t* p);

ast_type_t* parse_type_slice(parser_t* p);

ast_type_t* parse_type_generic(parser_t* p, ast_type_t* inner);

ast_slice_of_generic_args_t parse_slice_of_generic_args(parser_t* p);

ast_type_t* parse_type_fn_ptr(parser_t* p);

#endif // ! COMPILER_PARSER_PARSE_TYPE
