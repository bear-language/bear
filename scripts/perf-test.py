#!/usr/bin/env python3

import argparse
import importlib.util
import os
import random
import re
import statistics
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build"
BEARC = BUILD_DIR / "bearc" / "bearc"
OUT_DIR = ROOT / "build-perf" / "src"
WORKERS = os.cpu_count() or 1

HIR_SOURCES = sorted((ROOT / "tests" / "hir").glob("*.br"))
STD_SOURCES = sorted((ROOT / "bear" / "std").glob("*.br")) + sorted((ROOT / "tests" / "std").glob("*.br"))
CG_SOURCES = sorted((ROOT / "tests" / "cg").glob("*.br"))

STD_IMPORTS = frozenset(f"std/{p.name}" for p in (ROOT / "bear" / "std").glob("*.br"))
FILE_MOD = re.compile(r"^(\s*(?:hid\s+)?mod\s+\w+)\s*;", re.MULTILINE)
ERRORS = re.compile(r"^(\d+) errors? generated\.$", re.MULTILINE)
ANSI = re.compile(r"\x1b\[[0-9;]*m")
IMPORT = re.compile(r'^\s*import\s+"([^"]*)"\s*;.*$', re.MULTILINE)

_spec = importlib.util.spec_from_file_location("repeat_src", Path(__file__).resolve().parent / "repeat_src.py")
assert _spec is not None and _spec.loader is not None
repeat_src = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(repeat_src)


class Sample:
    def __init__(self, path: Path, body: str, imports: frozenset):
        self.path = path
        self.body = body
        self.imports = imports
        self.loc = body.count("\n") + 3


def build():
    for cmd in (
        ["cmake", "-S", ROOT, "-B", BUILD_DIR, "-DCMAKE_BUILD_TYPE=Release"],
        ["cmake", "--build", BUILD_DIR, "--target", "bearc", f"-j{WORKERS}"],
    ):
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stdout + res.stderr, file=sys.stderr)
            sys.exit(1)


def prepare(path: Path):
    text = path.read_text(encoding="utf-8")
    imports = IMPORT.findall(text)
    if any(not imp.startswith("std/") for imp in imports):
        return None
    body = IMPORT.sub("", text)
    body, file_mods = FILE_MOD.subn(r"\1 {", body)
    if not body.endswith("\n"):
        body += "\n"
    body += "}\n" * file_mods
    return Sample(path, body, frozenset(imports))


def header(imports) -> str:
    return "".join(f'import "{imp}";\n' for imp in sorted(imports))


def run_bearc(root: Path, flags, timeout: int):
    try:
        res = subprocess.run([BEARC, root, *flags], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None, 0
    found = ERRORS.search(ANSI.sub("", res.stdout + res.stderr))
    return res.returncode, int(found.group(1)) if found else 0


def usable(sample: Sample, timeout: int, kind: str) -> bool:
    with tempfile.TemporaryDirectory() as tmp:
        with open(Path(tmp) / "copies.br", "w", encoding="utf-8") as f:
            repeat_src.write_repeats(f, sample.body, 2, mod=True)
        root = Path(tmp) / "root.br"
        obj = Path(tmp) / "root.o"
        root.write_text(header(STD_IMPORTS) + 'import "copies.br";\n', encoding="utf-8")
        if kind == "codegen":
            code, errors = run_bearc(root, ["--emit-obj", "-o", obj, "--lib"], timeout)
            return code is not None and code >= 0 and errors == 0 and obj.exists()
        if kind == "check":
            code, errors = run_bearc(root, ["--check", "--lib"], timeout)
            return code == 0 and errors == 0
        code, errors = run_bearc(root, ["--check", "--lib"], timeout)
        return code is not None and code >= 0 and errors > 0


def candidates(sources, timeout: int, max_loc: int, kind: str):
    prepared = [s for s in map(prepare, sources) if s is not None and s.loc <= max_loc]
    with ThreadPoolExecutor(WORKERS) as pool:
        ok = list(pool.map(lambda s: usable(s, timeout, kind), prepared))
    return [s for s, good in zip(prepared, ok) if good]


def sample(pool, target: int, rng: random.Random, proportion: float):
    subset = rng.sample(pool, max(1, round(len(pool) * proportion)))
    chosen, loc = [], 0
    while loc < target:
        s = subset[len(chosen) % len(subset)]
        chosen.append(s)
        loc += s.loc
    return chosen, subset


def write_files(prefix: str, chosen, file_loc: int, first_mod: int):
    files, buf, buf_loc, idx = [], [], 0, first_mod

    def flush():
        nonlocal buf, buf_loc
        if not buf:
            return
        path = OUT_DIR / f"{prefix}_{len(files):03}.br"
        with open(path, "w", encoding="utf-8") as out:
            for s, mod_idx in buf:
                repeat_src.write_repeats(out, s.body, 1, mod=True, start=mod_idx)
        files.append(path)
        buf, buf_loc = [], 0

    for s in chosen:
        buf.append((s, idx))
        buf_loc += s.loc
        idx += 1
        if buf_loc >= file_loc:
            flush()
    flush()
    return files, idx


def write_root(name: str, files) -> Path:
    root = OUT_DIR / name
    with open(root, "w", encoding="utf-8") as out:
        out.write(header(STD_IMPORTS))
        for path in files:
            out.write(f'import "{path.name}";\n')
    return root


def count_loc(files) -> int:
    return sum(p.read_text(encoding="utf-8").count("\n") for p in files)


def groups(args):
    return [
        ("hir", HIR_SOURCES, args.hir_loc, "check"),
        ("hir-err", HIR_SOURCES, args.hir_err_loc, "errors"),
        ("std", STD_SOURCES, args.std_loc, "codegen"),
        ("cg", CG_SOURCES, args.cg_loc, "codegen"),
    ]


def pools(args):
    found = {}
    for name, sources, _, kind in groups(args):
        found[name] = candidates(sources, args.timeout, args.file_loc, kind)
        if not found[name]:
            sys.exit(f"no usable {name} samples")
    return found


def generate(args, usable, seed: int, verbose: bool = True):
    rng = random.Random(seed)

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    for old in OUT_DIR.glob("*.br"):
        old.unlink()

    files, next_mod, manifest = {}, 0, []
    for name, sources, target, kind in groups(args):
        pool = usable[name]
        chosen, subset = sample(pool, target, rng, args.sample)
        manifest += [f"{name} {smp.path.relative_to(ROOT)}" for smp in subset]
        files[name], next_mod = write_files(name.replace("-", "_"), chosen, args.file_loc, next_mod)
        if verbose:
            print(f"{name:<8}{len(subset):>4} of {len(pool):>3} usable/{len(sources):<4} samples ({kind}), "
                  f"{len(chosen)} copies, {count_loc(files[name])} LoC in {len(files[name])} files")

    clean = files["hir"] + files["std"] + files["cg"]
    codegen_files = files["std"] + files["cg"]
    roots = {
        "all": (write_root("mod.br", clean), count_loc(clean)),
        "codegen": (write_root("build.br", codegen_files), count_loc(codegen_files)),
        "errors": (write_root("errors.br", files["hir-err"]), count_loc(files["hir-err"])),
    }
    (OUT_DIR / "samples.txt").write_text("\n".join(manifest) + "\n", encoding="utf-8")
    if verbose:
        print(f"seed {seed}, sample {args.sample:g} -> {OUT_DIR} (picked samples in samples.txt)")
    return roots


def run_once(cmd, timeout: int):
    log = tempfile.TemporaryFile("w+", encoding="utf-8")
    start = time.perf_counter()
    proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT)
    deadline = start + timeout
    while True:
        pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
        if pid:
            break
        if time.perf_counter() > deadline:
            proc.kill()
            os.wait4(proc.pid, 0)
            return None
        time.sleep(0.005)
    elapsed = time.perf_counter() - start
    proc.returncode = os.waitstatus_to_exitcode(status)
    log.seek(0)
    found = ERRORS.search(ANSI.sub("", log.read()))
    log.close()
    errors = int(found.group(1)) if found else 0
    if proc.returncode < 0:
        errors = f"sig{-proc.returncode}"
    return elapsed, usage.ru_maxrss / 1024, errors


MODES = {
    "parse": ("all", ["--parse-only", "--lib"]),
    "check": ("all", ["--check", "--lib"]),
    "build": ("codegen", ["--emit-obj", "--lib", "-o", str(OUT_DIR / "build.o")]),
    "check-err": ("errors", ["--check", "--lib"]),
}
HEADER = f"{'mode':<10}{'LoC':>9}{'median':>10}{'best':>10}{'kLoC/s':>10}{'peak RSS':>12}{'errors':>8}"


def failed(name: str, res) -> bool:
    if res is None:
        return True
    if any(e.startswith("sig") for e in res["errors"]):
        return True
    return name != "check-err" and res["errors"] != {"0"}


def bench(roots, args, label: str = ""):
    results = {}
    for name in args.modes:
        which, flags = MODES[name]
        root, loc = roots[which]
        times, rss, codes = [], 0.0, set()
        for _ in range(args.reps):
            res = run_once([BEARC, root, *flags], args.timeout)
            if res is None:
                print(f"{label}{name:<10}{'timed out':>10}", flush=True)
                results[name] = None
                break
            elapsed, peak, errors = res
            times.append(elapsed)
            rss = max(rss, peak)
            codes.add(str(errors))
        else:
            med = statistics.median(times)
            results[name] = {"loc": loc, "median": med, "best": min(times), "rss": rss, "errors": codes}
            print(f"{label}{name:<10}{loc:>9}{med:>9.3f}s{min(times):>9.3f}s{loc / med / 1000:>10.1f}"
                  f"{rss:>9.1f} MB{','.join(sorted(codes)):>8}", flush=True)
    return results


def summarize(runs, args):
    print(f"\nacross {len(runs)} seeds ({runs[0][0]}..{runs[-1][0]}), median of {args.reps} reps each:")
    print(f"{'mode':<10}{'mean':>9}{'stdev':>9}{'fastest':>14}{'slowest':>14}{'kLoC/s':>9}{'peak RSS':>12}{'errors':>14}")
    for name in args.modes:
        per_seed = [(seed, res[name]) for seed, res in runs if res.get(name) is not None]
        if not per_seed:
            print(f"{name:<10}{'no results':>9}")
            continue
        medians = [r["median"] for _, r in per_seed]
        fast_seed, fast = min(per_seed, key=lambda sr: sr[1]["median"])
        slow_seed, slow = max(per_seed, key=lambda sr: sr[1]["median"])
        mean = statistics.mean(medians)
        stdev = statistics.stdev(medians) if len(medians) > 1 else 0.0
        kloc = statistics.mean(r["loc"] / r["median"] / 1000 for _, r in per_seed)
        rss = max(r["rss"] for _, r in per_seed)
        errs = sorted(int(e) for _, r in per_seed for e in r["errors"] if e.isdigit())
        err_range = f"{errs[0]}..{errs[-1]}" if errs and errs[0] != errs[-1] else str(errs[0] if errs else "?")
        fastest = f"{fast['median']:.3f}s (s{fast_seed})"
        slowest = f"{slow['median']:.3f}s (s{slow_seed})"
        print(f"{name:<10}{mean:>8.3f}s{stdev:>8.3f}s{fastest:>14}{slowest:>14}"
              f"{kloc:>9.1f}{rss:>9.1f} MB{err_range:>14}")


def main():
    parser = argparse.ArgumentParser(description="generate a large bear program from test sources and benchmark bearc")
    parser.add_argument("--seed", type=int, default=0, help="picks which samples are used and their order")
    parser.add_argument("--sample", type=float, default=1.0,
                        help="proportion (0, 1] of each group's usable samples to use")
    parser.add_argument("--hir-loc", type=int, default=100_000)
    parser.add_argument("--std-loc", type=int, default=100_000)
    parser.add_argument("--cg-loc", type=int, default=100_000)
    parser.add_argument("--hir-err-loc", type=int, default=100_000)
    parser.add_argument("--file-loc", type=int, default=5_000)
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--multiseed", type=int, nargs="?", const=10, default=None, metavar="N",
                        help="run N seeds (default 10) starting at --seed and report stats across them")
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--modes", nargs="+", default=["parse", "check", "build", "check-err"],
                        choices=["parse", "check", "build", "check-err"])
    args = parser.parse_args()
    if not 0 < args.sample <= 1:
        parser.error("--sample must be in (0, 1]")

    print("(perf tests) running:", flush=True)
    build()
    usable = pools(args)
    if args.multiseed is None:
        roots = generate(args, usable, args.seed)
        print(f"\n{HEADER}")
        results = bench(roots, args)
        return sum(failed(name, res) for name, res in results.items())

    runs = []
    print(f"\n{'seed':<6}{HEADER}")
    for seed in range(args.seed, args.seed + args.multiseed):
        roots = generate(args, usable, seed, verbose=False)
        runs.append((seed, bench(roots, args, label=f"{seed:<6}")))
    summarize(runs, args)
    return sum(failed(name, res) for _, results in runs for name, res in results.items())


if __name__ == "__main__":
    sys.exit(main())
