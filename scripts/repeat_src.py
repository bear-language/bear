#!/usr/bin/python3

# generate a large stress-test source by repeating a source file n times
# (optionally seperating each repeat into a distinct parallel module)
#
# usage:
#   ./scripts/repeat_src.py <src> <n> [-o out.br] [--mod] [--start i]

import argparse
import sys


def write_repeats(out, src: str, n: int, mod: bool = False, start: int = 0) -> None:
    if not src.endswith("\n"):
        src += "\n"
    for i in range(start, start + n):
        if mod:
            out.write(f"mod mod_{i} {{\n")
        out.write(src)
        if mod:
            out.write("}\n")
        out.write("\n")


def main() -> int:
    parser = argparse.ArgumentParser(description="repeat a source file n times")
    parser.add_argument("src", help="source file to repeat")
    parser.add_argument("n", type=int, help="number of copies")
    parser.add_argument("-o", "--out", help="output file (default: stdout)")
    parser.add_argument(
        "--mod",
        action="store_true",
        help="wrap each copy in its own `mod mod_<i> { ... }` (sibling modules)",
    )
    parser.add_argument("--start", type=int, default=0, help="first module index for --mod")
    args = parser.parse_args()

    if args.n < 0:
        parser.error("n must be non-negative")

    with open(args.src, "r", encoding="utf-8") as f:
        src = f.read()

    out = open(args.out, "w", encoding="utf-8") if args.out else sys.stdout
    try:
        write_repeats(out, src, args.n, args.mod, args.start)
    finally:
        if out is not sys.stdout:
            out.close()

    return 0


if __name__ == "__main__":
    sys.exit(main())
