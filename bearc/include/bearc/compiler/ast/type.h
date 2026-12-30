//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef COMPILER_AST_TYPE
#define COMPILER_AST_TYPE

#include "compiler/ast/expr.h"
#include "compiler/token.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum ast_type_tag {
    AST_TYPE_BASE,
    AST_TYPE_REF_PTR,
    AST_TYPE_ARR,
    AST_TYPE_SLICE,
    AST_TYPE_GENERIC,
    AST_TYPE_FN_PTR,
    AST_TYPE_TYPEOF,
    AST_TYPE_DECAY,
    AST_TYPE_STRUCT_AT,
    AST_TYPE_FN_PTR_PART,
    AST_TYPE_ANON_STRUCT,
    AST_TYPE_STRUCT_APPLY_GENERIC,
    AST_TYPE_INVALID,
} ast_type_tag_e;

typedef struct ast_type_base {
    token_ptr_slice_t id;
    bool mut;
} ast_type_base_t;

// shared by tags AST_TYPE_REF and AST_TYPE_PTR
typedef struct ast_type_ref {
    ast_type_t* inner;
    token_t* modifier; // & or *
    bool mut;
} ast_type_ref_t;

typedef struct ast_type_arr {
    ast_type_t* inner;
    ast_expr_t* size_expr;
    bool mut;
} ast_type_arr_t;

typedef struct ast_type_slice {
    ast_type_t* inner;
    bool mut;
} ast_type_slice_t;

typedef struct ast_type_generic {
    token_ptr_slice_t id;
    ast_slice_of_generic_args_t generic_args;
    bool mut;
} ast_type_generic_t;

typedef struct ast_slice_of_types {
    ast_type_t** start;
    size_t len;
} ast_slice_of_types_t;

typedef struct ast_type_fn_ptr {
    ast_slice_of_types_t param_types;
    /// optional if void
    ast_type_t* return_type;
    bool mut;
    bool pack;
} ast_type_fn_ptr_t;

typedef struct ast_type_wrapped {
    ast_type_t* inner;
} ast_type_wrapped_t;

typedef struct ast_type_of {
    ast_expr_t* of_expr;
    bool mut;
} ast_type_of_t;

typedef enum ast_fn_ptr_part_e {
    AST_FN_PTR_PART_PARAMS,
    AST_FN_PTR_PART_RETURN,
} ast_fn_ptr_part_e;

/// `params_type_of` or `return_type_of`
typedef struct ast_type_fn_ptr_part {
    ast_type_t* fn_ptr;
    ast_fn_ptr_part_e part;
} ast_type_fn_ptr_part_t;

typedef struct ast_type_struct_at {
    ast_type_t* struct_type;
    ast_expr_t* index;
} ast_type_struct_at_t;

typedef struct ast_type_anon_struct {
    ast_slice_of_types_t types;
    bool mut;
} ast_type_anon_struct_t;

typedef struct ast_type_struct_apply_generic {
    token_ptr_slice_t generic_id;
    ast_type_t* struct_type;
    bool mut;
} ast_type_struct_apply_generic_t;

typedef union ast_type_u {
    ast_type_base_t base;
    ast_type_ref_t ptr_ref;
    ast_type_arr_t arr;
    ast_type_generic_t generic;
    ast_type_slice_t slice;
    ast_type_fn_ptr_t fn_ptr;
    ast_type_of_t type_of;
    ast_type_wrapped_t decay;
    ast_type_fn_ptr_part_t fn_ptr_part;
    ast_type_struct_at_t struct_at;
    ast_type_anon_struct_t anon_struct;
    ast_type_struct_apply_generic_t struct_apply_generic;
} ast_type_u;

typedef struct ast_type {
    ast_type_u type;
    ast_type_tag_e tag;
    ast_type_t* canonical_base;
    token_t* first;
    token_t* last;
} ast_type_t;

typedef struct ast_type_with_contracts {
    token_t* id;
    ast_slice_of_exprs_t contract_ids;
    bool valid;
} ast_type_with_contracts_t;

static inline ast_type_t* type_try_inner(const ast_type_t* ty) {
    switch (ty->tag) {
    case AST_TYPE_REF_PTR:
        return ty->type.ptr_ref.inner;
    case AST_TYPE_ARR:
        return ty->type.arr.inner;
    case AST_TYPE_SLICE:
        return ty->type.slice.inner;
    case AST_TYPE_GENERIC:
    case AST_TYPE_FN_PTR:
    case AST_TYPE_TYPEOF:
    case AST_TYPE_DECAY:
    case AST_TYPE_FN_PTR_PART:
    case AST_TYPE_STRUCT_AT:
    case AST_TYPE_INVALID:
    case AST_TYPE_BASE:
    case AST_TYPE_ANON_STRUCT:
    case AST_TYPE_STRUCT_APPLY_GENERIC:
        break;
    }
    return NULL;
}

#endif // !COMPILER_AST_TYPE
