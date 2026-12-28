//     /                              /
//    /                              /
//   /_____  _____  _____  _____    /  _____   _  _  _____
//  /     / /____  /____/ /____/   /  /____/  /\  / /  __
// /_____/ /____  /    / /   \    /  /    /  /  \/ /____/
// Copyright (C) 2025-2026 Zachary Mahan
// Licensed under the Apache License 2.0. See LICENSE for details.

#include "bearc.h"
#include "cli/args.h"
#include "cli/import_path.h"
#include "cli/target.h"
#include "cli/versioning.h"
#include "compiler/compile.h"
#include "compiler/token.h"
#include "utils/ansi_codes.h"
#include "utils/file_io.h"
#include <stdio.h>
#include <string.h>

// private cli functions
void cli_help(void);
void cli_version(void);
int cli_compile(const bearc_args_t* args);
void cli_no_args(void);
void cli_announce_unknown_flag(void);
void warn_duplicate_flag(void);
void warn_too_many_input_files(void);
void warn_no_arg_for_import_path(void);
void warn_no_arg_for_output(void);
void warn_invalid_define(void);
void warn_too_many_defines(void);
void warn_no_arg_for_link_flag(void);
void warn_too_many_link_args(void);
void warn_no_arg_for_target(void);
void warn_unknown_target(const char* target);
// returns true on issue
bool check_link_args(const bearc_args_t* args);
// checks if the args are otherwise empty besides the specified flag
bool cli_args_otherwise_empty(bearc_args_t* args, cli_flag_e flag);

void do_cli_announce_incompatible_flags(void);

int bearc_compile_from_args(int argc, char** argv) {
    ansi_init();
    // parse and do preliminary validatation on args, convert to max 1 flag, 1 filename
    bearc_args_t args = parse_cli_args(argc, argv);

    // error that dispatched cli functions can return, default to inoffensive values

    bool err = false;

    if (args.flags[CLI_FLAG_ERR_UNKNOWN]) {
        cli_announce_unknown_flag();
        err = true;
    }
    if (args.flags[CLI_FLAG_ERR_DUPLICATE]) {
        warn_duplicate_flag();
        err = true;
    }
    if (args.flags[CLI_FLAG_ERR_TOO_MANY_INPUT_FILES]) {
        warn_too_many_input_files();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_IMPORT_PATH]) {
        warn_no_arg_for_import_path();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_OUTPUT]) {
        warn_no_arg_for_output();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_INVALID_DEFINE]) {
        warn_invalid_define();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_TOO_MANY_DEFINES]) {
        warn_too_many_defines();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_LINK_FLAG]) {
        warn_no_arg_for_link_flag();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_TOO_MANY_LINK_ARGS]) {
        warn_too_many_link_args();
        err = true;
    }

    if (args.flags[CLI_FLAG_ERR_NO_ARGUMENT_PROVIDED_TO_TARGET]) {
        warn_no_arg_for_target();
        err = true;
    }

    if (args.target && !is_known_target(args.target)) {
        warn_unknown_target(args.target);
        err = true;
    }

    if (args.flags[CLI_FLAG_LIB] && args.flags[CLI_FLAG_EXE]) {
        do_cli_announce_incompatible_flags();
        err = true;
    }

    // no compilation options
    if (args.flags[CLI_FLAG_HELP]) {
        if (!cli_args_otherwise_empty(&args, CLI_FLAG_HELP)) {
            do_cli_announce_incompatible_flags();
            err = true;
        }
        if (!err) {
            cli_help();
        }
        return 0;
    }
    if (args.flags[CLI_FLAG_VERSION]) {
        if (!cli_args_otherwise_empty(&args, CLI_FLAG_VERSION)) {
            do_cli_announce_incompatible_flags();
            err = true;
        }
        if (!err) {
            cli_version();
        }
        return 0;
    }

    if (args.flags[CLI_FLAG_ERR_FILE_NAME_TOO_LONG]) {

        printf("%s(bearc)%s file name exessively long\n", ansi_bold(), ansi_reset());
        err = true;
    }

    if (!args.input_file_name && cli_args_otherwise_empty(&args, CLI_FLAG_ERR_UNKNOWN)) {
        cli_no_args();
        return 0;
    }

    // basic input file validation
    if (!args.input_file_name) {
        printf("%s(bearc)%s no root file provided\n", ansi_bold_reset(), ansi_reset());

        err = true;
    }

    if (args.input_file_name != NULL
        && !file_exists_on_import_path(args.input_file_name, ".", &args)) {
        printf("%s(bearc)%s error: %sfile does not exist: %s'%s'\n%s", ansi_bold_reset(),
               ansi_bold_red(), ansi_reset(), ansi_bold(), args.input_file_name, ansi_reset());
        err = true;
    }

    if (check_link_args(&args)) {
        err = true;
    }

    if (err) {
        return -1;
    }
    // compilation
    int err_code = 0;
    if (strlen(args.input_file_name)) {
        err_code = cli_compile(&args);
    }
    return err_code;
}

void cli_help(void) {
    const char* usage_title = "usage:\n";
    const char* usage = "        bearc";
    const char* lbrack = " [";
    const char* usage_options = "options";
    const char* rbrack = "]\n";
    const char* options_title = "options:\n";
    const char* usage_args = " <file_name>";
    const char* usage_args_flags = "flags";
    const char* options = "        [--version | -V]  display current bearc version\n"
                          "        [--help | -h]     display this help message\n\n";
    const char* flags_title = "flags:\n";
    const char* flags
        = "        --silent             suppress all compiler diagnostics\n"
          "        --token-table        print a list of lexed tokens\n"
          "        --pretty-print       print a syntax tree diagram\n"
          "        --file-graph         list all compiled files with their dependencies\n"
          "        --parse-only         stop compilation after parsing\n"
          "        --check              check code for correctness, but do not output machine "
          "code\n"
          "        --compact-diags      print diagnostics that are vertically compact\n"
          "        --terse, -t          only print error and warning diagnostics\n"
          "        --strict-syntax, -s  stop compilation after parsing when syntax errors are "
          "found\n"
          "        --warn-cyclic-import issue a warning when a file imports cyclically\n"
          "        --all-src-locs, -a   show all source code locations, even in chained "
          "diagnostics\n"
          "        --lib                build as library\n"
          "        --exe                build as executable: default, requiring main()\n"
          "        --emit-obj           emit an object file only, without linking\n"
          "        --emit-llvm          emit textual LLVM IR only\n"
          "        --debug, -g          build for debuggin\n"
          "        --single-thread      do all compiler work on the main thread\n"
          "        --forward-env        provide all environment variables as `std..env..NAME`\n"
          "        -O0, -O1, -O2, -O3   set the optimization level: -O0 is the default\n"
          "        --dump-hir           print out high-level intermediate representation\n\n";
    const char* flags_w_args_title = "flags with arguments:\n";
    const char* flags_w_args
        = "        --import-path, -I <import_dirs...>  supply import paths\n"
          "        --compile, -c     <root_file>       compile from a root file\n"
          "        --output, -o      <output_file>     specify an output file\n"
          "        --target <triple>                   compile for another platform, like "
          "aarch64-linux-gnu\n"
          "        -D<name>[=<value>]                  provide `std..env..<name>` as a str\n"
          "        <file.o | file.a | file.so>...      link these into the executable\n"
          "        -L<dir>                             search for libraries in a directory\n"
          "        -l<name>                            link a library\n"
          "        --link-arg <arg>                    pass an argument to the linker\n"

        ;
    const char* options_color = ansi_bold_yellow();
    const char* flags_color = ansi_bold_cyan();
    printf("%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s\n",
           ansi_bold_cyan(), ansi_underline(), usage_title, ansi_reset(), ansi_bold_green(), usage,
           ansi_bold_reset(), lbrack, options_color, usage_options, ansi_bold_reset(), rbrack,
           ansi_bold_green(), usage, ansi_bold_reset(), usage_args, lbrack, flags_color,
           usage_args_flags, ansi_bold_reset(), rbrack, options_color, ansi_underline(),
           options_title, ansi_reset(), options, flags_color, ansi_underline(), flags_title,
           ansi_reset(), flags, flags_color, ansi_underline(), flags_w_args_title, ansi_reset(),
           flags_w_args);
}

void cli_version(void) { printf("bearc " BEARC_VERSION_STR "\n"); }

int cli_compile(const bearc_args_t* args) {
    int error_code = compile_file(args);
    token_maps_free(); // after all operations involving token lookups are done
    return error_code;
}

void do_license_text(void) {
    printf("Bear Compiler Copyright (C) 2025-2026 Zachary Mahan\n\n"
           "Licensed under the Apache License, Version 2.0 (the \"License\");\n"
           "you may not use this file except in compliance with the License.\n"
           "You may obtain a copy of the License at\n\n"
           "https://www.apache.org/licenses/LICENSE-2.0\n\n"
           "Unless required by applicable law or agreed to in writing, software\n"
           "distributed under the License is distributed on an \"AS IS\" BASIS,\n"
           "WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.\n"
           "See the License for the specific language governing permissions and\n"
           "limitations under the License.\n\n");
}

void cli_no_args(void) {
    printf("run '%sbearc%s --help%s' to see available operations.\n\n", ansi_bold_green(),
           ansi_bold_reset(), ansi_reset());

    /* do_license_text(); */

    cli_version();
}
void cli_announce_unknown_flag(void) {
    printf("%s(bearc)%s unknown flag(s)\n", ansi_bold(), ansi_reset());
}

void warn_duplicate_flag(void) {
    printf("%s(bearc)%s duplicate flag(s)\n", ansi_bold(), ansi_reset());
}

void warn_too_many_input_files(void) {
    printf("%s(bearc)%s too many input file(s) provided\n", ansi_bold(), ansi_reset());
}

void do_cli_announce_incompatible_flags(void) {
    printf("%s(bearc)%s incompatible flags\n", ansi_bold(), ansi_reset());
}

bool cli_args_otherwise_empty(bearc_args_t* args, cli_flag_e flag) {
    if (args->input_file_name != NULL || args->link_arg_cnt != 0 || args->target != NULL) {
        return false;
    }
    for (size_t i = 0; i < CLI_FLAG__NUM; i++) {
        if (args->flags[i] == true && i != flag) {
            return false;
        }
    }
    return true;
}

void warn_no_arg_for_import_path(void) {
    printf("%s(bearc)%s no arguments provided for import-path\n", ansi_bold(), ansi_reset());
}

void warn_no_arg_for_output(void) {
    printf("%s(bearc)%s no argument provided for output\n", ansi_bold(), ansi_reset());
}

void warn_invalid_define(void) {
    printf("%s(bearc)%s invalid define: expected -D<name> or -D<name>=<value>, where <name> is an "
           "identifier\n",
           ansi_bold(), ansi_reset());
}

void warn_too_many_defines(void) {
    printf("%s(bearc)%s too many defines provided, the most is %d\n", ansi_bold(), ansi_reset(),
           CLI_ARGS_MAX_DEFINE_COUNT);
}

void warn_no_arg_for_link_flag(void) {
    printf("%s(bearc)%s no argument provided for -L, -l, or --link-arg\n", ansi_bold(),
           ansi_reset());
}

void warn_too_many_link_args(void) {
    printf("%s(bearc)%s too many linker inputs and flags provided, the most is %d\n", ansi_bold(),
           ansi_reset(), CLI_ARGS_MAX_LINK_ARG_COUNT);
}

void warn_no_arg_for_target(void) {
    printf("%s(bearc)%s no argument provided for --target\n", ansi_bold(), ansi_reset());
}

void warn_unknown_target(const char* target) {
    printf("%s(bearc)%s unknown target: '%s', expected a triple like x86_64-linux-gnu\n",
           ansi_bold(), ansi_reset(), target);
}

bool check_link_args(const bearc_args_t* args) {
    if (args->link_arg_cnt == 0 || args->flags[CLI_FLAG_CHECK] || args->flags[CLI_FLAG_PARSE_ONLY]
        || args->flags[CLI_FLAG_EMIT_LLVM]) {
        return false;
    }
    if (args->flags[CLI_FLAG_LIB] || args->flags[CLI_FLAG_EMIT_OBJ]) {
        printf("%s(bearc)%s linker inputs and flags are only for executables, not --lib or "
               "--emit-obj\n",
               ansi_bold(), ansi_reset());
        return true;
    }
    bool err = false;
    for (size_t i = 0; i < args->link_arg_cnt; i++) {
        const cli_link_arg_t arg = args->link_args[i];
        const bool is_file = arg.kind == CLI_LINK_ARG_OBJECT || arg.kind == CLI_LINK_ARG_LIBRARY;
        if (is_file && !file_exists(arg.value)) {
            printf("%s(bearc)%s error: %sfile does not exist: %s'%s'\n%s", ansi_bold_reset(),
                   ansi_bold_red(), ansi_reset(), ansi_bold(), arg.value, ansi_reset());
            err = true;
        }
    }
    return err;
}
