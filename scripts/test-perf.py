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
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build"
BEARC = BUILD_DIR / "bearc" / "bearc"
OUT_DIR = ROOT / "build-perf" / "src"
SPAWN_RSS = ROOT / "build-perf" / "spawn_rss"
CC = os.environ.get("CC", "cc")
SMALL_DIR = OUT_DIR / "small"
HUGE_DIR = OUT_DIR / "huge"
WORKERS = os.cpu_count() or 1
# `ru_maxrss` is in bytes on macOS and KiB on Linux
RSS_PER_MB = 1024 * 1024 if sys.platform == "darwin" else 1024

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
    SPAWN_RSS.parent.mkdir(parents=True, exist_ok=True)
    for cmd in (
        ["cmake", "-S", ROOT, "-B", BUILD_DIR, "-DCMAKE_BUILD_TYPE=Release"],
        ["cmake", "--build", BUILD_DIR, "--target", "bearc", f"-j{WORKERS}"],
        [CC, "-O2", Path(__file__).resolve().parent / "spawn_rss.c", "-o", SPAWN_RSS],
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


def write_files(prefix: str, chosen, file_loc: int, first_mod: int, out_dir: Path = OUT_DIR):
    files, buf, buf_loc, idx = [], [], 0, first_mod

    def flush():
        nonlocal buf, buf_loc
        if not buf:
            return
        path = out_dir / f"{prefix}_{len(files):03}.br"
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


def pick(pool, target: int, rng: random.Random):
    """picks samples that fit in what's left of `target` LoC until none do (at least one)"""
    chosen, loc = [], 0
    while fits := [s for s in pool if s.loc <= target - loc]:
        s = rng.choice(fits)
        chosen.append(s)
        loc += s.loc
    return chosen or [min(pool, key=lambda s: s.loc)]


def import_edges(layout: str, n_files: int, rng: random.Random):
    """which files the root and each file import, as (root's, per file's) lists of file indices"""
    children = [[] for _ in range(n_files)]
    if layout == "flat":
        return list(range(n_files)), children
    if layout == "chain":
        for i in range(n_files - 1):
            children[i].append(i + 1)
    elif layout == "tree":
        for i in range(1, n_files):
            children[(i - 1) // TREE_FANOUT].append(i)
    elif layout == "graph":
        # random earlier parent, plus a few extra forward edges
        parent = [0] * n_files
        for i in range(1, n_files):
            parent[i] = rng.randrange(i)
            children[parent[i]].append(i)
        for i in range(n_files - 1):
            for j in rng.sample(range(i + 1, n_files), min(rng.randint(0, 2), n_files - i - 1)):
                if j not in children[i]:
                    children[i].append(j)
        # and a few back to ancestors, each closing a cycle
        for i in range(1, n_files):
            ancestors, a = [], i
            while a:
                a = parent[a]
                ancestors.append(a)
            for a in rng.sample(ancestors, min(rng.randint(0, 2), len(ancestors))):
                if a not in children[i]:
                    children[i].append(a)
    return [0], children


def generate_small(pool, names, rng: random.Random):
    """writes the small check programs: a root that imports only the std files its samples use,
    holding the code itself when there's one file, else importing files in the mode's layout"""
    SMALL_DIR.mkdir(parents=True, exist_ok=True)
    for old in SMALL_DIR.glob("*.br"):
        old.unlink()
    roots = {}
    for name in names:
        n_files, file_loc, layout = SMALL[name]
        prefix = name.replace("-", "_")
        per_file = [pick(pool, file_loc or rng.randint(*RAND_LOC), rng) for _ in range(n_files)]
        imports = frozenset().union(*(s.imports for chosen in per_file for s in chosen))
        root = SMALL_DIR / f"{prefix}.br"
        paths = [SMALL_DIR / f"{prefix}_{i}.br" for i in range(n_files)] if n_files > 1 else []
        root_imports, children = import_edges(layout, n_files, rng)
        idx = 0
        with open(root, "w", encoding="utf-8") as out:
            out.write(header(imports))
            if n_files == 1:
                for s in per_file[0]:
                    repeat_src.write_repeats(out, s.body, 1, mod=True, start=idx)
                    idx += 1
            else:
                out.writelines(f'import "{paths[i].name}";\n' for i in root_imports)
        for i, path in enumerate(paths):
            with open(path, "w", encoding="utf-8") as out:
                out.writelines(f'import "{paths[c].name}";\n' for c in children[i])
                for s in per_file[i]:
                    repeat_src.write_repeats(out, s.body, 1, mod=True, start=idx)
                    idx += 1
        roots[name] = (root, count_loc([root, *paths]))
    return roots


def write_root(name: str, files, out_dir: Path = OUT_DIR) -> Path:
    root = out_dir / name
    with open(root, "w", encoding="utf-8") as out:
        out.write(header(STD_IMPORTS))
        for path in files:
            out.write(f'import "{path.name}";\n')
    return root


def count_loc(files) -> int:
    return sum(p.read_text(encoding="utf-8").count("\n") for p in files)


def take_files(files, target: int):
    """the first of `files` that add up to at least `target` LoC"""
    taken, loc = [], 0
    for path in files:
        if loc >= target:
            break
        taken.append(path)
        loc += count_loc([path])
    return taken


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


def write_groups(args, usable, rng: random.Random, scale: float, out_dir: Path, verbose: bool):
    """samples each group to its LoC target times `scale`, returning its files and picked samples"""
    files, next_mod, manifest = {}, 0, []
    for name, sources, target, kind in groups(args):
        pool = usable[name]
        chosen, subset = sample(pool, round(target * scale), rng, args.sample)
        manifest += [f"{name} {smp.path.relative_to(ROOT)}" for smp in subset]
        files[name], next_mod = write_files(name.replace("-", "_"), chosen, args.file_loc, next_mod,
                                            out_dir)
        if verbose:
            print(f"  {name:<8}{len(subset):>4} of {len(pool):>3} usable/{len(sources):<4} samples ({kind}), "
                  f"{len(chosen)} copies, {count_loc(files[name])} LoC in {len(files[name])} files")
    return files, manifest


def write_roots(files, out_dir: Path, prefix: str = ""):
    clean = files["hir"] + files["std"] + files["cg"]
    codegen_files = files["std"] + files["cg"]
    return {
        f"{prefix}all": (write_root("mod.br", clean, out_dir), count_loc(clean)),
        f"{prefix}codegen": (write_root("build.br", codegen_files, out_dir), count_loc(codegen_files)),
        f"{prefix}errors": (write_root("errors.br", files["hir-err"], out_dir), count_loc(files["hir-err"])),
    }


def generate(args, usable, seed: int, verbose: bool = True):
    rng = random.Random(seed)

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    for old in OUT_DIR.glob("*.br"):
        old.unlink()

    if verbose:
        print("samples:\nlarge:")
    files, manifest = write_groups(args, usable, rng, 1.0, OUT_DIR, verbose)
    roots = write_roots(files, OUT_DIR)
    opt_files = take_files(files["std"], args.opt_loc // 2) + take_files(files["cg"], args.opt_loc // 2)
    roots["codegen-opt"] = (write_root("build_opt.br", opt_files), count_loc(opt_files))
    small = [name for name in args.modes if name in SMALL]
    if small:
        roots |= generate_small(usable["hir"], small, rng)
    if any(name in HUGE for name in args.modes):
        # scaled so the checked program is --huge-loc
        HUGE_DIR.mkdir(parents=True, exist_ok=True)
        for old in HUGE_DIR.glob("*.br"):
            old.unlink()
        if verbose:
            print("huge:")
        scale = args.huge_loc / (args.hir_loc + args.std_loc + args.cg_loc)
        files, _ = write_groups(args, usable, rng, scale, HUGE_DIR, verbose)
        roots |= write_roots(files, HUGE_DIR, "huge-")
    (OUT_DIR / "samples.txt").write_text("\n".join(manifest) + "\n", encoding="utf-8")
    if verbose:
        print(f"seed {seed}, sample {args.sample:g} -> {OUT_DIR} (picked samples in samples.txt)")
    return roots


def run_once(cmd, timeout: int):
    """spawned through spawn_rss, which reports bearc's own peak RSS and times it"""
    log = tempfile.TemporaryFile("w+", encoding="utf-8")
    with tempfile.NamedTemporaryFile("r", encoding="utf-8") as result:
        subprocess.run([SPAWN_RSS, result.name, str(timeout), *map(str, cmd)], stdout=log,
                       stderr=subprocess.STDOUT, check=True)
        fields = result.read().split()
    if fields == ["timeout"]:
        log.close()
        return None
    elapsed, maxrss, status = float(fields[0]), int(fields[1]), int(fields[2])
    returncode = os.waitstatus_to_exitcode(status)
    log.seek(0)
    found = ERRORS.search(ANSI.sub("", log.read()))
    log.close()
    errors = int(found.group(1)) if found else 0
    if returncode < 0:
        errors = f"sig{-returncode}"
    return elapsed, maxrss / RSS_PER_MB, errors

MODES = {
    "parse": ("all", ["--parse-only", "--lib"]),
    "check": ("all", ["--check", "--lib"]),
    "build": ("codegen", ["--emit-obj", "--lib", "-o", str(OUT_DIR / "build.o")]),
    "build-g": ("codegen", ["--emit-obj", "--lib", "-g", "-o", str(OUT_DIR / "build.o")]),
    "build-O2": ("codegen-opt", ["--emit-obj", "--lib", "-O2", "-o", str(OUT_DIR / "build.o")]),
    "check-err": ("errors", ["--check", "--lib"]),
}
# the large modes again, scaled up, 1 rep each
HUGE = {
    "huge-parse": ("huge-all", ["--parse-only", "--lib"]),
    "huge-check": ("huge-all", ["--check", "--lib"]),
    "huge-build": ("huge-codegen", ["--emit-obj", "--lib", "-o", str(HUGE_DIR / "build.o")]),
    "huge-check-err": ("huge-errors", ["--check", "--lib"]),
}
MODES |= HUGE
# small programs, checked many times to show per-invocation cost: name -> (files, ~LoC per file)
LAYOUTS = ("flat", "chain", "tree", "graph")
# LoC per file, None for random in RAND_LOC
SMALL_LOCS = {"100": 100, "500": 500, "1000": 1000, "rand": None}
SMALL = {
    **{f"small-{loc}": (1, n_loc, "flat") for loc, n_loc in SMALL_LOCS.items()},
    **{f"small-{n}x{loc}": (n, n_loc, "flat")
       for n in (5, 10, 20, 40, 80, 160) for loc, n_loc in SMALL_LOCS.items()},
    **{f"{layout}-{n}x{loc}": (n, n_loc, layout)
       for layout in LAYOUTS[1:] for n in (20, 40, 80, 160)
       for loc, n_loc in SMALL_LOCS.items()},
}
TREE_FANOUT = 3
RAND_LOC = (50, 1000)
MODES |= {name: (name, ["--check", "--lib"]) for name in SMALL}
HEADER = (f"{'mode':<16}{'LoC':>9}{'median':>10}{'best':>10}{'kLoC/s':>10}{'peak RSS':>12}"
          f"{'KB/LoC':>9}{'errors':>8}")


def fmt_time(seconds: float, name: str, width: int) -> str:
    """seconds for the large modes, milliseconds for the small ones"""
    if name in SMALL:
        return f"{seconds * 1000:>{width - 2}.2f}ms"
    return f"{seconds:>{width - 1}.3f}s"


def failed(name: str, res) -> bool:
    if res is None:
        return True
    if any(e.startswith("sig") for e in res["errors"]):
        return True
    return not name.endswith("check-err") and res["errors"] != {"0"}


def bench(roots, args, names, label: str = ""):
    """small modes show progress in place, then print sorted by kLoC/s"""
    results, rows = {}, []
    small = names[0] in SMALL
    live = small and sys.stdout.isatty()
    for i, name in enumerate(names):
        if live:
            print(f"\r\033[K{label}[{i + 1}/{len(names)}] {name}", end="", flush=True)
        which, flags = MODES[name]
        root, loc = roots[which]
        times, rss, codes = [], 0.0, set()
        for _ in range(args.small_reps if small else 1 if name in HUGE else args.reps):
            res = run_once([BEARC, root, *flags], args.timeout)
            if res is None:
                results[name] = None
                row = (0.0, f"{label}{name:<16}{'timed out':>10}")
                break
            elapsed, peak, errors = res
            times.append(elapsed)
            rss = max(rss, peak)
            codes.add(str(errors))
        else:
            med = statistics.median(times)
            results[name] = {"loc": loc, "median": med, "best": min(times), "rss": rss, "errors": codes}
            row = (loc / med / 1000,
                   f"{label}{name:<16}{loc:>9}{fmt_time(med, name, 10)}{fmt_time(min(times), name, 10)}"
                   f"{loc / med / 1000:>10.1f}{rss:>9.1f} MB{rss * 1024 / loc:>9.2f}"
                   f"{','.join(sorted(codes)):>8}")
        if small:
            rows.append(row)
        else:
            print(row[1], flush=True)
    if live:
        print("\r\033[K", end="")
    for _, line in sorted(rows, key=lambda r: r[0], reverse=True):
        print(line, flush=True)
    return results


def sections(args):
    """the large modes, then a table per small layout"""
    large = [name for name in args.modes if name not in SMALL and name not in HUGE]
    huge = [name for name in args.modes if name in HUGE]
    small = f"--check only, median of {args.small_reps} reps, by kLoC/s"
    titles = {"flat": "flat imports", "chain": "a chain", "tree": f"a tree (fanout {TREE_FANOUT})",
              "graph": "a random graph (with cycles)"}
    return [(names, title) for names, title in (
        (large, f"large programs, median of {args.reps} reps"),
        (huge, "huge programs, 1 rep"),
        *(([name for name in args.modes if name in SMALL and SMALL[name][2] == layout],
           f"small programs, {titles[layout]}, {small}") for layout in LAYOUTS),
    ) if names]


def summarize(runs, args):
    reps = f"{args.reps} reps each" + (f" ({args.small_reps} for small programs)" if any(n in SMALL for n in args.modes) else "")
    print(f"\nacross {len(runs)} seeds ({runs[0][0]}..{runs[-1][0]}), median of {reps}:")
    print(f"{'mode':<16}{'mean':>10}{'stdev':>10}{'fastest':>16}{'slowest':>16}{'kLoC/s':>9}{'peak RSS':>12}"
          f"{'KB/LoC':>9}{'errors':>14}")
    for name in args.modes:
        per_seed = [(seed, res[name]) for seed, res in runs if res.get(name) is not None]
        if not per_seed:
            print(f"{name:<16}{'no results':>10}")
            continue
        medians = [r["median"] for _, r in per_seed]
        fast_seed, fast = min(per_seed, key=lambda sr: sr[1]["median"])
        slow_seed, slow = max(per_seed, key=lambda sr: sr[1]["median"])
        mean = statistics.mean(medians)
        stdev = statistics.stdev(medians) if len(medians) > 1 else 0.0
        kloc = statistics.mean(r["loc"] / r["median"] / 1000 for _, r in per_seed)
        rss = max(r["rss"] for _, r in per_seed)
        kb_per_loc = max(r["rss"] * 1024 / r["loc"] for _, r in per_seed)
        errs = sorted(int(e) for _, r in per_seed for e in r["errors"] if e.isdigit())
        err_range = f"{errs[0]}..{errs[-1]}" if errs and errs[0] != errs[-1] else str(errs[0] if errs else "?")
        fastest = f"{fmt_time(fast['median'], name, 0).strip()} (s{fast_seed})"
        slowest = f"{fmt_time(slow['median'], name, 0).strip()} (s{slow_seed})"
        print(f"{name:<16}{fmt_time(mean, name, 10)}{fmt_time(stdev, name, 10)}{fastest:>16}{slowest:>16}"
              f"{kloc:>9.1f}{rss:>9.1f} MB{kb_per_loc:>9.2f}{err_range:>14}")


def main():
    parser = argparse.ArgumentParser(description="generate a large bear program from test sources and benchmark bearc")
    parser.add_argument("--seed", type=int, default=0, help="picks which samples are used and their order")
    parser.add_argument("--sample", type=float, default=1.0,
                        help="proportion (0, 1] of each group's usable samples to use")
    parser.add_argument("--hir-loc", type=int, default=100_000)
    parser.add_argument("--std-loc", type=int, default=100_000)
    parser.add_argument("--cg-loc", type=int, default=100_000)
    parser.add_argument("--hir-err-loc", type=int, default=100_000)
    parser.add_argument("--opt-loc", type=int, default=50_000, help="LoC built by build-O2, half std and half cg")
    parser.add_argument("--file-loc", type=int, default=5_000)
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--huge-loc", type=int, default=5_000_000, help="LoC checked by the huge-* modes")
    parser.add_argument("--small-reps", type=int, default=25, help="reps for the small-* modes")
    parser.add_argument("--multiseed", type=int, nargs="?", const=10, default=None, metavar="N",
                        help="run N seeds (default 10) starting at --seed and report stats across them")
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--modes", nargs="+", default=list(MODES), choices=list(MODES))
    args = parser.parse_args()
    if not 0 < args.sample <= 1:
        parser.error("--sample must be in (0, 1]")

    print("(perf tests) running:", flush=True)
    build()
    usable = pools(args)
    if args.multiseed is None:
        roots = generate(args, usable, args.seed)
        results = {}
        for names, title in sections(args):
            print(f"\n{title}:\n{HEADER}")
            results |= bench(roots, args, names)
        return sum(failed(name, res) for name, res in results.items())

    runs = []
    for seed in range(args.seed, args.seed + args.multiseed):
        roots = generate(args, usable, seed, verbose=False)
        results = {}
        for names, title in sections(args):
            print(f"\n{title}:\n{'seed':<6}{HEADER}")
            results |= bench(roots, args, names, label=f"{seed:<6}")
        runs.append((seed, results))
    summarize(runs, args)
    return sum(failed(name, res) for _, results in runs for name, res in results.items())


if __name__ == "__main__":
    sys.exit(main())
