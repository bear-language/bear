//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#ifndef CLI_ARGS_H
#define CLI_ARGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLI_ARGS_MAX_FILE_NAME_LENGTH 1024
#define CLI_ARGS_MAX_FLAG_LENGTH 32
#define CLI_ARGS_MAX_IMPORT_PATH_COUNT 512
#define CLI_ARGS_MAX_DEFINE_COUNT 512
#define CLI_ARGS_MAX_LINK_ARG_COUNT 1024

#ifdef __cplusplus
extern "C" {
#endif

typedef enum cli_flag {
    CLI_FLAG_ERR_UNKNOWN,
    CLI_FLAG_HELP,
    CLI_FLAG_VERSION,
    CLI_FLAG_TOKEN_TABLE,
    CLI_FLAG_PRETTY_PRINT,
    CLI_FLAG_SILENT,
    CLI_FLAG_FILE_GRAPH,
    CLI_FLAG_COMPILE,
    CLI_FLAG_IMPORT_PATH,
    CLI_FLAG_PARSE_ONLY,
    CLI_FLAG_OUTPUT,
    CLI_FLAG_COMPACT_DIAGS,
    CLI_FLAG_TERSE,
    CLI_FLAG_STRICT_SYNTAX,
    CLI_FLAG_ALL_SRC_LOCS,
    CLI_FLAG_WARN_CYCLIC_IMPORT,
    CLI_FLAG_DUMP_HIR,
    CLI_FLAG_CHECK,
    CLI_FLAG_LIB,
    CLI_FLAG_EXE,
    CLI_FLAG_EMIT_OBJ,
    CLI_FLAG_EMIT_LLVM,
    CLI_FLAG_DEBUG,
    CLI_FLAG_SINGLE_THREAD,
    CLI_FLAG_FORWARD_ENV,
    CLI_FLAG_ERR_DUPLICATE,
    CLI_FLAG_ERR_FILE_NAME_TOO_LONG,
    CLI_FLAG_ERR_TOO_MANY_INPUT_FILES,
    CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_IMPORT_PATH,
    CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_OUTPUT,
    CLI_FLAG_ERR_INVALID_DEFINE,
    CLI_FLAG_ERR_TOO_MANY_DEFINES,
    CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_LINK_FLAG,
    CLI_FLAG_ERR_TOO_MANY_LINK_ARGS,
    CLI_FLAG__NUM,
} cli_flag_e;

typedef enum cli_link_arg_kind {
    CLI_LINK_ARG_OBJECT,  // path of a `.o`
    CLI_LINK_ARG_LIBRARY, // path of a `.a`, `.so`, etc.
    CLI_LINK_ARG_LIB_DIR, // `-L<dir>`
    CLI_LINK_ARG_LIB,     // `-l<name>`
    CLI_LINK_ARG_RAW,     // `--link-arg`, passed as is to the C compiler that links
} cli_link_arg_kind_e;

typedef struct cli_link_arg {
    cli_link_arg_kind_e kind;
    char* value;
} cli_link_arg_t;

typedef struct bearc_args {
    char* import_paths[CLI_ARGS_MAX_IMPORT_PATH_COUNT];
    /// `NAME` or `NAME=value` of each `-D`, in order
    char* defines[CLI_ARGS_MAX_DEFINE_COUNT];
    /// in order, since the order of libraries matters
    cli_link_arg_t link_args[CLI_ARGS_MAX_LINK_ARG_COUNT];
    bool flags[CLI_FLAG__NUM];
    char* input_file_name;
    char* output_file_name;
    uint16_t import_path_cnt;
    uint16_t define_cnt;
    uint16_t link_arg_cnt;
    uint8_t opt_level; // 0-3, from -O0 (default) to -O3
} bearc_args_t;

typedef struct {
    char name[CLI_ARGS_MAX_FLAG_LENGTH];
    cli_flag_e flag;
} cli_flag_long_mapping_t;

extern cli_flag_long_mapping_t cli_flag_long_map[];

bearc_args_t parse_cli_args(int argc, char** argv);

/// whether code could name it, as in `std..env..NAME`
bool is_valid_define_name(const char* name, size_t len);

#ifdef __cplusplus
}
#endif

#endif // !CLI_ARGS_H
