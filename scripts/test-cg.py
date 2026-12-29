#!/usr/bin/env python3

import argparse
import os
import shutil
import signal
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST_ROOT = ROOT / "tests"
BUILD_DIR = ROOT / "build-test"
BEARC = [BUILD_DIR / "bearc" / "bearc"]
CC = [os.environ.get("CC", "cc")]
os.environ["BEAR_TEST_FORWARDED"] = "1"  # for `--forward-env`

TIMEOUT_S = 10
WORKERS = os.cpu_count() or 1
BUILD_TYPE = "DebugWithOpt"

# every test also runs at each of these, on top of its own args (which default to -O0)
OPT_LEVELS = ([], ["-O1"], ["-O2"], ["-O3"])

TRAP = "trap"
TRAP_SIGNALS = (signal.SIGILL, signal.SIGTRAP)
PANIC = "panic"

TESTS = [
    (["cg/00.br"], 0),
    (["cg/01.br"], 42),
    (["cg/02.br"], 7),
    (["cg/03.br"], 255),
    (["cg/04.br"], 0),
    (["cg/05.br"], 9),
    (["cg/01.br", "--emit-obj"], 42),
    (["cg/06.br"], 255),
    (["cg/07.br"], 255),
    (["cg/08.br"], 255),
    (["cg/09.br"], 255),
    (["cg/10.br"], 255),
    (["cg/11.br"], TRAP),
    (["cg/12.br"], 255),
    (["cg/13.br"], 223),
    (["cg/14.br"], 0),
    (["cg/16.br"], 0),
    (["cg/17.br"], 0),
    (["cg/17.br", "-g"], 0),
    (["cg/18.br"], 0, "Hello, World!\n"),
    (["cg/19.br"], 0),
    (["cg/19.br", "-g"], 0),
    (["cg/20.br"], 0),
    (["cg/20.br", "-g"], 0),
    (["cg/21.br"], 0, "hello\nworld\nlang\n"),
    (["cg/22.br"], 0, "freed junk #0freed junk #1\n"),
    (["cg/06.br", "-g"], 255),
    (["cg/11.br", "--debug"], TRAP),
    (["cg/10.br", "-g"], 255),
    (["cg/13.br", "-g"], 223),
    (["cg/14.br", "-g"], 0),
    (["cg/15.br", "-g"], PANIC, ("null pointer dereference", "cg/15.br:3:27")),
    (["cg/23.br"], 0),
    (["cg/23.br", "-g"], 0),
    (
        ["cg/24.br", "-g"],
        PANIC,
        ("index out of bounds: the len is 3 but the index is 3", "cg/24.br:3:36"),
    ),
    (
        ["cg/25.br", "-g"],
        PANIC,
        ("slice range 2...=4 is invalid for len 4", "cg/25.br:3:44"),
    ),
    (["cg/27.br", "--", "foo", "bar baz"], 3, "foo\nbar baz\n"),
    (["cg/27.br", "--", *map(str, range(299))], 300 & 0xFF),
    (
        ["cg/26.br", "-g"],
        PANIC,
        ("index out of bounds: the len is 2 but the index is 5", "cg/26.br:12:12"),
    ),
    (["cg/28.br"], 42),
    (["cg/30.br"], 44),
    (["cg/30.br", "-g"], 44),
    (["cg/31.br"], 77),
    (["cg/31.br", "-g"], 77),
    (["cg/32.br"], 7, "a%d|tail"),
    (["cg/32.br", "-g"], 7, "a%d|tail"),
    (["cg/33.br"], 31, "a\0b|AZAZ|\0y"),
    (["cg/33.br", "-g"], 31, "a\0b|AZAZ|\0y"),
    (["cg/34.br"], 111),
    (["cg/34.br", "-g"], 111),
    (
        ["cg/35.br"],
        0,
        "write 1\nread 1\ngot 1\nread 2 into call\ntake 2\ndrop 2\nread 3 discarded\nend\ndrop 3\ndrop 1\n",
    ),
    (
        ["cg/35.br", "-g"],
        0,
        "write 1\nread 1\ngot 1\nread 2 into call\ntake 2\ndrop 2\nread 3 discarded\nend\ndrop 3\ndrop 1\n",
    ),
    (["cg/36.br"], 42),
    (["cg/36.br", "-g"], 42),
    (["cg/37.br"], 42),
    (["cg/37.br", "-g"], 42),
    (["cg/38.br"], PANIC, ("n must be positive", "cg/38.br:7:5")),
    (["cg/38.br", "-g"], PANIC, ("n must be positive", "cg/38.br:7:5")),
    (["cg/39.br"], PANIC, ("explicit panic", "cg/39.br:4:5")),
    (["cg/39.br", "-g"], PANIC, ("explicit panic", "cg/39.br:4:5")),
    (["cg/40.br"], PANIC, ("non-positive", "cg/40.br:11:42")),
    (["cg/40.br", "-g"], PANIC, ("non-positive", "cg/40.br:11:42")),
    (["cg/41.br"], 44),
    (["cg/41.br", "-g"], 44),
    (["cg/42.br"], 42),
    (["cg/42.br", "-g"], 42),
    (["cg/43.br"], 32),
    (["cg/43.br", "-g"], 32),
    (["cg/44.br"], 42),
    (["cg/44.br", "-g"], 42),
    (["cg/45.br"], 61),
    (["cg/45.br", "-g"], 61),
    (["cg/46.br"], 42),
    (["cg/46.br", "-g"], 42),
    (["cg/47.br"], 42),
    (["cg/47.br", "-g"], 42),
    (["cg/48.br"], 42),
    (["cg/48.br", "-g"], 42),
    (["cg/49.br"], 42),
    (["cg/49.br", "-g"], 42),
    (["cg/50.br"], 42),
    (["cg/50.br", "-g"], 42),
    (["cg/51.br"], 42),
    (["cg/51.br", "-g"], 42),
    (["cg/52.br"], 42, "a 12\ndrop 21\ndrop 10\nb 31\nc 17\n"),
    (["cg/52.br", "-g"], 42, "a 12\ndrop 21\ndrop 10\nb 31\nc 17\n"),
    (["cg/53.br"], 42),
    (["cg/53.br", "-g"], 42),
    (["cg/54.br"], 0, "Hello, World!\n"),
    (["cg/55.br"], 0, "in_compt == false\n"),
    (["cg/55.br", "-g"], 0),
    (["cg/56.br"], 42),
    (["cg/56.br", "-g"], 42),
    (["cg/57.br"], 42),
    (["cg/57.br", "-g"], 42),
    (["cg/58.br"], 0),
    (["cg/58.br", "-g"], 1),
    (["cg/59.br"], 77),
    (["cg/59.br", "-g"], 77),
    (["cg/60.br"], 0),
    (["cg/60.br", "-g"], 0),
    (["cg/61.br"], 0),
    (["cg/61.br", "-g"], 0),
    (["cg/62.br"], 42, "make\nmake\nend\ndrop\ndrop\n"),
    (["cg/62.br", "-g"], 42, "make\neat\ndrop\nmake\nmake\ndrop\nend\ndrop\n"),
    (["cg/63.br"], 2),
    (["cg/63.br", "-g"], PANIC, ("x too small", "cg/63.br:6:5")),
    (["cg/64.br"], 0),
    (["cg/64.br", "-g"], PANIC, ("assertion failed", "cg/64.br:5:5")),
    (["cg/65.br"], PANIC, ("unresolved todo: small n", "cg/65.br:7:35")),
    (["cg/65.br", "-g"], PANIC, ("unresolved todo: small n", "cg/65.br:7:35")),
    (["cg/66.br"], PANIC, ("unresolved todo", "cg/66.br:3:22")),
    (["cg/66.br", "-g"], PANIC, ("unresolved todo", "cg/66.br:3:22")),
    (["cg/67.br"], 42, "drop\n"),
    (["cg/67.br", "-g"], 42, "drop\n"),
    (["cg/68.br"], 42),
    (["cg/68.br", "-g"], 42),
    (["cg/69.br"], 42),
    (["cg/69.br", "-g"], 42),
    (["cg/70.br"], 42),
    (["cg/70.br", "-g"], 42),
    (["cg/71.br"], 0, "got: summed result: 0\n"),
    (
        ["cg/71.br", "--", "1.5", "2", "-0.25"],
        0,
        "got: 1.5, 2, -0.25\nsummed result: 3.25\n",
    ),
    (
        ["cg/71.br", "-g", "--", "1.5", "2", "-0.25"],
        0,
        "got: 1.5, 2, -0.25\nsummed result: 3.25\n",
    ),
    (["cg/72.br"], 42),
    (["cg/72.br", "-g"], 42),
    (["cg/73.br"], 42),
    (["cg/73.br", "-g"], 42),
    (["cg/74.br"], 42),
    (["cg/74.br", "-g"], 42),
    (["cg/75.br"], 42),
    (["cg/75.br", "-g"], 43),
    (["cg/76.br"], 42),
    (["cg/76.br", "-g"], 42),
    (["cg/77.br"], 42),
    (["cg/77.br", "-g"], 42),
    (["cg/78.br"], 42),
    (["cg/78.br", "-g"], 42),
    (["cg/80.br"], 33),
    (["cg/80.br", "-g"], 33),
    (["cg/82.br"], 42),
    (["cg/82.br", "-g"], 42),
    (["cg/85.br"], 42),
    (["cg/85.br", "-g"], 42),
    (["cg/87.br"], 42),
    (["cg/87.br", "-g"], 42),
    (["cg/89.br"], 42),
    (["cg/89.br", "-g"], 42),
    (["cg/83.br"], 42),
    (["cg/83.br", "-g"], 42),
    (["cg/84.br", "-g"], PANIC, ("slice range 1...5 is invalid for len 4", "cg/84.br:5:36")),
    (["cg/90.br"], 42),
    (["cg/90.br", "-g"], 42),
    (["cg/91.br"], 42),
    (["cg/91.br", "-g"], 42),
    (
        ["cg/79.br", "-DGREETING=hi there", "--forward-env", "-DPATH=mine"],
        42,
        "hi there 8\n",
    ),
    (
        ["cg/79.br", "-g", "-DGREETING=hi there", "--forward-env", "-DPATH=mine"],
        42,
        "hi there 8\n",
    ),
    (["cg/28.br", "-g"], 42),
    (
        ["cg/29.br"],
        0,
        "drop 3\ndrop 2\ndrop 4\ntake 5\ndrop 5\ndrop 10\ndrop 11\ndrop 7\nend 1\ndrop 6\ndrop 1\n",
    ),
    (
        ["cg/29.br", "-g"],
        0,
        "drop 3\ndrop 2\ndrop 4\ntake 5\ndrop 5\ndrop 10\ndrop 11\ndrop 7\nend 1\ndrop 6\ndrop 1\n",
    ),
]

# each file becomes its own object, then they're linked together
LINK_TESTS = [
    (["cg/81/main.br", "cg/81/lib.br"], 42),
]

C_LINK_TESTS = [
    ["{main}", "{dir}/outer.o", "{dir}/inner.o"],
    ["-I", ".", "{dir}/outer.o", "{dir}/inner.o", "{main}"],
    ["{main}", "{dir}/outer.o", "{dir}/libinner.a"],
    ["-L{dir}", "-linner", "{dir}/outer.o", "{main}"],
    ["{dir}/libinner.a", "{main}", "{dir}/outer.o"],
    ["{main}", "-L", "{dir}", "-l", "outer", "-l", "inner"],
    ["{main}", "{dir}/outer.o", "--link-arg", "-L{dir}", "--link-arg=-linner"],
    *([*opt, "cg/88/main.br", "{dir}/lib.o"] for opt in (*OPT_LEVELS, ["-g"])),
]
BAD_LINK_TESTS = [
    ["{main}", "{dir}/missing.o"],
    ["{main}", "-L"],
    ["{main}", "-l"],
    ["{main}", "--link-arg"],
    ["{main}", "--link-arg="],
    ["{main}", "--target"],
    ["{main}", "--target=nope"],
    ["{main}", "--target=sparc-linux-gnu"],
    ["{main}", "--lib", "{dir}/outer.o"],
    ["{main}", "--emit-obj", "-linner"],
    ["{dir}/outer.o"],
    ["{main}", "{dir}/outer.o"],
]


def build():
    for cmd in (
        [
            "cmake",
            "-S",
            ROOT,
            "-B",
            BUILD_DIR,
            f"-DCMAKE_BUILD_TYPE={BUILD_TYPE}",
            "-DTEST=ON",
        ],
        ["cmake", "--build", BUILD_DIR, "--target", "bearc", f"-j{WORKERS}"],
    ):
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stdout + res.stderr, file=sys.stderr)
            sys.exit(1)


IS_TTY = sys.stdout.isatty()


def status(text):
    if IS_TTY:
        width = shutil.get_terminal_size().columns - 1
        print(f"\r\033[K{text[:width]}", end="", flush=True)


def collect(label, jobs):
    failures = []
    status(f"({label}) 0/{len(jobs)} done")
    for done, job in enumerate(as_completed(jobs), 1):
        if msg := job.result():
            failures.append(msg)
            status("")
            print(f" [!] TEST FAILED: {msg}", flush=True)
        status(f"({label}) {done}/{len(jobs)} done, {len(failures)} failure(s)")
    status("")
    return failures


def step(cmd, **kwargs):
    try:
        return subprocess.run(
            cmd, capture_output=True, text=True, timeout=TIMEOUT_S, **kwargs
        )
    except subprocess.TimeoutExpired:
        return None


# where an object file says what it's for
TARGETS = {
    "x86_64-linux-gnu": (18, b"\x3e\0"),
    "aarch64-linux-gnu": (18, b"\xb7\0"),
    "i686-linux-gnu": (18, b"\x03\0"),
    "x86_64-apple-macos": (4, b"\x07\0\0\x01"),
    "arm64-apple-macos": (4, b"\x0c\0\0\x01"),
    "x86_64-w64-mingw32": (0, b"\x64\x86"),
    "aarch64-w64-mingw32": (0, b"\x64\xaa"),
}
TARGET_TESTS = [(triple, "cg/89.br", magic) for triple, magic in TARGETS.items()] + [
    (triple, "std/target_cg.br", magic)
    for triple, magic in TARGETS.items()
    if "linux-gnu" in triple or "macos" in triple
]


def run(index, args, expected, tmp, expected_stdout=None):
    name = " ".join(args)
    exe_args = []
    if "--" in args:
        args, exe_args = args[: args.index("--")], args[args.index("--") + 1 :]
    obj = Path(tmp) / f"{index}.o"
    exe = Path(tmp) / f"{index}"

    emit_obj = "--emit-obj" in args

    res = step([*BEARC, *args, "-o", obj if emit_obj else exe], cwd=TEST_ROOT)
    if res is None:
        return f"{name}: bearc timed out"
    if res.returncode != 0:
        return f"{name}: bearc exited with {res.returncode}\n{res.stderr}"

    if emit_obj:
        res = step([*CC, obj, "-o", exe])
        if res is None:
            return f"{name}: link timed out"
        if res.returncode != 0:
            return f"{name}: link failed\n{res.stderr}"

    res = step([exe, *exe_args])
    if res is None:
        return f"{name}: executable timed out"
    if expected == PANIC:
        msg, loc = expected_stdout
        if (
            -res.returncode == signal.SIGABRT
            and res.stderr.startswith(f"panic: {msg}\n  --> /")
            and res.stderr.endswith(f"/tests/{loc}\n")
        ):
            return None
        return f"{name}: expected a panic w/ {expected_stdout!r}, got {res.returncode}: {res.stderr!r}"
    if expected == TRAP:
        if -res.returncode in TRAP_SIGNALS:
            return None
        return f"{name}: expected a trap, got exit code {res.returncode}"
    if res.returncode < 0:
        return f"{name}: something funky happended with signal {-res.returncode}"
    if res.returncode != expected:
        return f"{name}: expected exit code {expected}, got {res.returncode}"
    if expected_stdout is not None and res.stdout != expected_stdout:
        return f"{name}: expected stdout {expected_stdout!r}, got {res.stdout!r}"
    return None


def run_linked(index, opt, files, as_archive, by_bearc, expected, tmp):
    name = " ".join(
        [
            *opt,
            *files,
            "(archive)" if as_archive else "(objects)",
            "(linked by bearc)" if by_bearc else "(linked by cc)",
        ]
    )
    outs = []
    for i, file in enumerate(files):
        lib_args = [] if i == 0 else ["--lib"] if as_archive else ["--lib", "--emit-obj"]
        ext = "a" if lib_args == ["--lib"] else "o"
        out = Path(tmp) / f"linked-{index}-{i}.{ext}"
        res = step(
            [*BEARC, file, *opt, *(lib_args or ["--emit-obj"]), "-o", out], cwd=TEST_ROOT
        )
        if res is None or res.returncode != 0:
            return f"{name}: bearc failed on {file}\n{res.stderr if res else 'timed out'}"
        outs.append(out)
    exe = Path(tmp) / f"linked-{index}"
    if by_bearc:
        res = step([*BEARC, files[0], *opt, *outs[1:], "-o", exe], cwd=TEST_ROOT)
    else:
        res = step([*CC, *outs, "-o", exe])
    if res is None or res.returncode != 0:
        return f"{name}: link failed\n{res.stderr if res else 'timed out'}"
    res = step([exe])
    if res is None:
        return f"{name}: executable timed out"
    if res.returncode != expected:
        return f"{name}: expected exit code {expected}, got {res.returncode}"
    return None


def run_target(index, triple, file, magic, tmp):
    name = f"{file} --target={triple}"
    obj = Path(tmp) / f"target-{index}.o"
    res = step(
        [*BEARC, file, "--target", triple, "--emit-obj", "-o", obj], cwd=TEST_ROOT
    )
    if res is None or res.returncode != 0:
        return f"{name}: bearc failed\n{res.stdout + res.stderr if res else 'timed out'}"
    offset, expected = magic
    got = obj.read_bytes()[offset : offset + len(expected)]
    return None if got == expected else f"{name}: wrong kind of object: {got.hex()}"


def build_c_objects(c_dir):
    c_dir.mkdir()
    for file in ("cg/86/outer.c", "cg/86/inner.c", "cg/88/lib.c"):
        name = Path(file).stem
        src, obj = TEST_ROOT / file, c_dir / f"{name}.o"
        subprocess.run([*CC, "-c", src, "-o", obj], check=True)
        subprocess.run(["ar", "rcs", c_dir / f"lib{name}.a", obj], check=True)


def run_c_linked(index, args, expected, c_dir, tmp):
    name = " ".join(args)
    args = [a.format(main="cg/86/main.br", dir=c_dir) for a in args]
    exe = Path(tmp) / f"c-linked-{index}"
    res = step([*BEARC, "-o", exe, *args], cwd=TEST_ROOT)
    if res is None:
        return f"{name}: bearc timed out"
    if expected is None:
        refused = res.returncode > 0 and not exe.exists()
        return None if refused else f"{name}: expected an error, got {res.returncode}"
    if res.returncode != 0:
        return f"{name}: bearc exited with {res.returncode}\n{res.stdout}{res.stderr}"
    res = step([exe])
    if res is None:
        return f"{name}: executable timed out"
    if res.returncode != expected:
        return f"{name}: expected exit code {expected}, got {res.returncode}"
    return None


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--target", help="triple to test, which this machine must be able to run")
    if target := parser.parse_args().target:
        BEARC.extend(["--target", target])
        CC[:] = ["clang", f"--target={target}"]


def main():
    parse_args()
    build()

    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(WORKERS) as pool:
        cases = [
            ([*opt, *args], expected, *stdout)
            for opt in OPT_LEVELS
            for args, expected, *stdout in TESTS
        ]
        jobs = [
            pool.submit(run, i, args, expected, tmp, *stdout)
            for i, (args, expected, *stdout) in enumerate(cases)
        ]
        linked = [
            (opt, files, as_archive, by_bearc, expected)
            for opt in OPT_LEVELS
            for as_archive in (False, True)
            for by_bearc in (False, True)
            for files, expected in LINK_TESTS
        ]
        jobs += [
            pool.submit(run_linked, i, opt, files, as_archive, by_bearc, expected, tmp)
            for i, (opt, files, as_archive, by_bearc, expected) in enumerate(linked)
        ]
        c_dir = Path(tmp) / "c"
        build_c_objects(c_dir)
        c_linked = [(args, 42) for args in C_LINK_TESTS]
        c_linked += [(args, None) for args in BAD_LINK_TESTS]
        jobs += [
            pool.submit(run_c_linked, i, args, expected, c_dir, tmp)
            for i, (args, expected) in enumerate(c_linked)
        ]
        jobs += [
            pool.submit(run_target, i, *case, tmp) for i, case in enumerate(TARGET_TESTS)
        ]
        failures = collect("cg tests", jobs)

    total = len(jobs)
    print(f"(cg tests) {total - len(failures)}/{total} passed")
    sys.exit(len(failures))


if __name__ == "__main__":
    main()
