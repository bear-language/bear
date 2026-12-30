#!/usr/bin/env python3

import importlib.util
import re
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

_spec = importlib.util.spec_from_file_location(
    "test_cg", Path(__file__).resolve().parent / "test-cg.py"
)
assert _spec is not None and _spec.loader is not None
cg = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cg)

PRINT_STDOUT = (
    "plain 7 owned\n"
    "-42\n"
    "1.25\n"
    "false\n"
    "255\n"
    "2 + 3 = 5\n"
    "{escaped} and {inner}\n"
    "no holes at all\n"
    "abc\n"
    "[ff] [0XFF] [101] [0o10] [-7]\n"
    "[   42] [42   ] [ 42  ] [   ab] [**mid**]\n"
    "[-0042] [+0042] [0x00ff] [+3] [ 3]\n"
    "[3.14] [   2.500] [1.2e+04 ] [+0.5] [-0001.50]\n"
    "[true  ] [     c] [---own---] [9]\n"
    "[0xffffffffffffffff] [toolong] [-8000000000000000]\n"
    "len = 7, p = (3, -4)\n"
)

RUN_TESTS = [
    (["std/arrlist_cg.br"], 42),
    (["std/arrlist_cg.br", "-g"], 42),
    (["std/arrlist_ref_cg.br"], 42),
    (["std/arrlist_ref_cg.br", "-g"], 42),
    (["std/string_cg.br"], 42),
    (["std/string_cg.br", "-g"], 42),
    (["std/print_cg.br"], 42, PRINT_STDOUT),
    (["std/print_cg.br", "-g"], 42, PRINT_STDOUT),
    (["std/memory_cg.br"], 42),
    (["std/memory_cg.br", "-g"], 42),
    (["std/rc_cg.br"], 42),
    (["std/rc_cg.br", "-g"], 42),
    (["std/sync_cg.br"], 42),
    (["std/sync_cg.br", "-g"], 42),
    (["std/multiarrlist_cg.br"], 0),
    (["std/arena_cg.br"], 42),
    (["std/arena_cg.br", "-g"], 42),
    (["std/function_cg.br"], 42),
    (["std/function_cg.br", "-g"], 42),
    (["std/functional_cg.br"], 42),
    (["std/functional_cg.br", "-g"], 42),
    (["std/multiarrlist_cg.br", "-g"], 0),
    (["std/fs_cg.br"], 42),
    (["std/fs_cg.br", "-g"], 42),
    (["std/fs_dir_cg.br"], 42),
    (["std/fs_dir_cg.br", "-g"], 42),
    (["std/clone_cg.br"], 42),
    (["std/clone_cg.br", "-g"], 42),
    (["std/fd_cg.br"], 42, "one\ntwo\n"),
    (["std/fd_cg.br", "-g"], 42, "one\ntwo\n"),
    (["std/rw_cg.br"], 42),
    (["std/rw_cg.br", "-g"], 42),
    (["std/io_cg.br"], 42),
    (["std/io_cg.br", "-g"], 42),
    (["std/target_cg.br"], 42),
    (["std/time_cg.br"], 42),
    (["std/time_cg.br", "-g"], 42),
    (["std/hashmap_cg.br"], 42),
    (["std/hashmap_cg.br", "-g"], 42),
]

DIAG_TESTS = [
    ("std/arrlist_hir.br", 6),
    ("std/sync_hir.br", 13),
    ("std/function_hir.br", 6),
    ("std/functional_hir.br", 16),
    ("std/hashmap_hir.br", 8),
]

SUMMARY = re.compile(r"^(\d+) (?:error|warning|note|tip)s? generated\.$", re.MULTILINE)
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def check_diags(path, expected):
    res = cg.step([*cg.BEARC, path, "-I", "lib", "--check", "--lib"], cwd=cg.TEST_ROOT)
    if res is None:
        return f"{path}: bearc timed out"
    if res.returncode < 0:
        return f"{path}: bearc crashed with signal {-res.returncode}\n{res.stderr}"
    out = ANSI.sub("", res.stdout + res.stderr)
    got = sum(int(n) for n in SUMMARY.findall(out))
    if got != expected:
        return f"{path}: expected {expected} diagnostics, got {got}"
    return None


def main():
    cg.parse_args()
    cg.build()

    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(cg.WORKERS) as pool:
        cases = [
            ([*opt, *args], expected, *stdout)
            for opt in cg.OPT_LEVELS
            for args, expected, *stdout in RUN_TESTS
        ]
        jobs = [
            pool.submit(cg.run, i, args, expected, tmp, *stdout)
            for i, (args, expected, *stdout) in enumerate(cases)
        ]
        jobs += [
            pool.submit(check_diags, path, expected) for path, expected in DIAG_TESTS
        ]
        failures = cg.collect("std tests", jobs)

    total = len(jobs)
    print(f"(std tests) {total - len(failures)}/{total} passed")
    sys.exit(len(failures))


if __name__ == "__main__":
    main()
