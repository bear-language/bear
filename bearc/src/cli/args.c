//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "cli/args.h"
#include "compiler/token.h"
#include "stddef.h"
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

bool is_valid_cli_flag_long(const char* flag);
cli_flag_e search_cli_long_flags_for_valid_flag(const char* flag);

const cli_flag_e short_flag_map[UCHAR_MAX] = {
    ['h'] = CLI_FLAG_HELP,          ['V'] = CLI_FLAG_VERSION,      ['c'] = CLI_FLAG_COMPILE,
    ['I'] = CLI_FLAG_IMPORT_PATH,   ['o'] = CLI_FLAG_OUTPUT,       ['t'] = CLI_FLAG_TERSE,
    ['s'] = CLI_FLAG_STRICT_SYNTAX, ['a'] = CLI_FLAG_ALL_SRC_LOCS, ['g'] = CLI_FLAG_DEBUG,
};

// LONG FLAG NAME MAP
cli_flag_long_mapping_t cli_flag_long_map[] = {{"help", CLI_FLAG_HELP},
                                               {"version", CLI_FLAG_VERSION},
                                               {"pretty-print", CLI_FLAG_PRETTY_PRINT},
                                               {"token-table", CLI_FLAG_TOKEN_TABLE},
                                               {"silent", CLI_FLAG_SILENT},
                                               {"file-graph", CLI_FLAG_FILE_GRAPH},
                                               {"import-path", CLI_FLAG_IMPORT_PATH},
                                               {"compile", CLI_FLAG_COMPILE},
                                               {"parse-only", CLI_FLAG_PARSE_ONLY},
                                               {"output", CLI_FLAG_OUTPUT},
                                               {"compact-diags", CLI_FLAG_COMPACT_DIAGS},
                                               {"terse", CLI_FLAG_TERSE},
                                               {"strict-syntax", CLI_FLAG_STRICT_SYNTAX},
                                               {"all-src-locs", CLI_FLAG_ALL_SRC_LOCS},
                                               {"warn-cyclic-import", CLI_FLAG_WARN_CYCLIC_IMPORT},
                                               {"check", CLI_FLAG_CHECK},
                                               {"dump-hir", CLI_FLAG_DUMP_HIR},
                                               {"lib", CLI_FLAG_LIB},
                                               {"exe", CLI_FLAG_EXE},
                                               {"emit-obj", CLI_FLAG_EMIT_OBJ},
                                               {"emit-llvm", CLI_FLAG_EMIT_LLVM},
                                               {"debug", CLI_FLAG_DEBUG},
                                               {"single-thread", CLI_FLAG_SINGLE_THREAD},
                                               {"forward-env", CLI_FLAG_FORWARD_ENV}};
static bool is_valid_cli_flag_short(const char* arg) {
    return strlen(arg) == 2 && arg[0] == '-' && short_flag_map[(unsigned char)arg[1]];
}
static bool check_illegal_duplicate(bearc_args_t* args, cli_flag_e flag) {
    // duplicate of these are fine, since meaning is understood and multiple chains could be useful
    if (flag == CLI_FLAG_IMPORT_PATH) {
        return false;
    }

    if (args->flags[flag]) {
        args->flags[CLI_FLAG_ERR_DUPLICATE] = true;
        return true;
    }
    return false;
}

static bool is_opt_level_flag(const char* arg) {
    return strlen(arg) == 3 && arg[0] == '-' && arg[1] == 'O' && arg[2] >= '0' && arg[2] <= '3';
}

static bool is_define(const char* arg) { return arg[0] == '-' && arg[1] == 'D'; }

static bool is_flag(const char* arg) {
    return is_valid_cli_flag_long(arg) || is_valid_cli_flag_short(arg) || is_opt_level_flag(arg)
           || is_define(arg);
}

bool is_valid_define_name(const char* name, size_t len) {
    if (len == 0 || (len == 1 && name[0] == '_')) {
        return false;
    }
    src_loc_t loc = {0};
    return token_build(name, len, &loc).type == TOK_IDENTIFIER; // so not a keyword
}

static void do_define(char* define, bearc_args_t* args) {
    if (!is_valid_define_name(define, strcspn(define, "="))) {
        args->flags[CLI_FLAG_ERR_INVALID_DEFINE] = true;
    } else if (args->define_cnt == CLI_ARGS_MAX_DEFINE_COUNT) {
        args->flags[CLI_FLAG_ERR_TOO_MANY_DEFINES] = true;
    } else {
        args->defines[args->define_cnt] = define;
        args->define_cnt++;
    }
}

static void do_import_path(int argc, char** argv, bearc_args_t* args, int* count) {
    int start = *count;
    (*count)++;
    while (args->import_path_cnt < CLI_ARGS_MAX_IMPORT_PATH_COUNT && *count < argc
           && !is_flag(argv[*count])) {
        args->import_paths[args->import_path_cnt] = argv[*count];
        args->import_path_cnt++;
        (*count)++;
    }
    // backtrack overshoot (since count will be incremented again at the end of the
    // loop)
    (*count)--;
    if (*count == start) {
        args->flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_IMPORT_PATH] = true;
    }
}

static void do_output_file(int argc, char** argv, bearc_args_t* args, int* count) {
    if (args->flags[CLI_FLAG_OUTPUT]) {
        return;
    }
    if (*count + 1 < argc && !is_flag(argv[*count + 1])) {
        args->output_file_name = argv[*count + 1];
        (*count)++;
    } else {
        args->flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_OUTPUT] = true;
    }
}

bearc_args_t parse_cli_args(int argc, char** argv) {
    bearc_args_t args = {.flags = {0},
                         .input_file_name = NULL,
                         .output_file_name = NULL,
                         .import_paths = {0},
                         .import_path_cnt = 0,
                         .defines = {0},
                         .define_cnt = 0,
                         .opt_level = 0};
    int count = 1;
    while (count < argc) {
        // -O0 to -O3, the last one wins like in clang
        if (is_opt_level_flag(argv[count])) {
            args.opt_level = (uint8_t)(argv[count][2] - '0');
        } else if (is_define(argv[count])) {
            do_define(argv[count] + 2, &args);
        }
        // attempt to extract the char from a -<something> flag
        else if (is_valid_cli_flag_short(argv[count])) {
            cli_flag_e flag = short_flag_map[(unsigned char)argv[count][1]];
            if (check_illegal_duplicate(&args, flag)) {
                return args;
            }
            if (flag == CLI_FLAG_IMPORT_PATH) {
                do_import_path(argc, argv, &args, &count);
            }
            if (flag == CLI_FLAG_OUTPUT) {
                do_output_file(argc, argv, &args, &count);
            }

            args.flags[flag] = true;
        }
        // extract from a --<something> flag
        else if (is_valid_cli_flag_long(argv[count])) {
            cli_flag_e flag = search_cli_long_flags_for_valid_flag(argv[count]);
            if (check_illegal_duplicate(&args, flag)) {
                return args;
            }
            if (flag == CLI_FLAG_IMPORT_PATH) {
                do_import_path(argc, argv, &args, &count);
            }
            if (flag == CLI_FLAG_OUTPUT) {
                do_output_file(argc, argv, &args, &count);
            }
            args.flags[flag] = true;
        } else {
            if (strlen(argv[count]) >= 2 && argv[count][0] == '-') {
                args.flags[CLI_FLAG_ERR_UNKNOWN] = true; // invalid flag
            } else if (!args.input_file_name) {
                // try to interpret as filename, deal with faulty filenames later
                if (strlen(argv[count]) < CLI_ARGS_MAX_FILE_NAME_LENGTH - 1) {
                    args.input_file_name = argv[count];
                } else {
                    args.flags[CLI_FLAG_ERR_FILE_NAME_TOO_LONG] = true;
                }
            } else {
                args.flags[CLI_FLAG_ERR_TOO_MANY_INPUT_FILES] = true;
            }
        }
        ++count;
    }
    return args;
}

bool is_valid_cli_flag_long(const char* flag) {
    size_t FLAG_PREFIX_LENGTH = 2;

    if (strlen(flag) < FLAG_PREFIX_LENGTH + 1) {
        return false; // too short to be valid
    }
    if (flag[0] != '-' || flag[1] != '-') {
        return false; // must start with --
    }

    const char* flag_long_name = flag + FLAG_PREFIX_LENGTH;

    if (strlen(flag_long_name) >= CLI_ARGS_MAX_FLAG_LENGTH - 1) {
        return false; // would overflow buffer if copied
    }

    for (size_t i = 0; i < (sizeof cli_flag_long_map / sizeof cli_flag_long_map[0]); i++) {
        if (strcmp(cli_flag_long_map[i].name, flag_long_name) == 0) {
            return true;
        }
    }
    return false;
}

// linear lookup, which is fast until that option list gets real long
cli_flag_e search_cli_long_flags_for_valid_flag(const char* flag) {
    size_t FLAG_PREFIX_LENGTH = 2;
    for (size_t i = 0; i < (sizeof cli_flag_long_map / sizeof cli_flag_long_map[0]); i++) {
        if (strcmp(cli_flag_long_map[i].name, (flag + FLAG_PREFIX_LENGTH)) == 0) {
            return cli_flag_long_map[i].flag;
        }
    }
    return CLI_FLAG_ERR_UNKNOWN;
}
