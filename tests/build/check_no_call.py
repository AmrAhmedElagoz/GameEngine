#!/usr/bin/env python3
"""Check that a function's machine code contains no call (F1.6, R15).

Run by the ctest "build.fiber_context_no_call": the disassembly of
ge_test_tag_lookup (tests/unit/base/fiber_context_test.cpp), a tag lookup
through the inline per-fiber accessor, must contain no call and no jump to
another function (a tail call), and must contain the inline thread-local access
itself (--expect: %fs on Linux, %gs:0x58 on Windows), so the check cannot pass
on a function it did not find. Given several files (the objects of a test
binary), the one that defines the function is checked.
llvm-objdump (--disassemble-symbols) or GNU objdump (--disassemble=).
Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys


def disassemble(objdump, symbol, path):
    flag = "--disassemble=" if pathlib.Path(objdump).name == "objdump" else "--disassemble-symbols="
    result = subprocess.run([objdump, "-d", "-r", "--no-show-raw-insn", flag + symbol, str(path)],
                            capture_output=True, text=True, check=False)
    lines, inside = [], False
    for line in result.stdout.splitlines():
        if re.match(rf"^[0-9a-f]+ <{re.escape(symbol)}>:", line):
            inside = True
            continue
        if inside:
            if not line.strip() or re.match(r"^[0-9a-f]+ <", line):
                break
            lines.append(line)
    return lines


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--objdump", required=True)
    ap.add_argument("--symbol", required=True)
    ap.add_argument("--expect", required=True, help="regex the code must contain")
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()

    bodies = [(f, disassemble(a.objdump, a.symbol, f)) for f in a.files]
    bodies = [(f, body) for f, body in bodies if body]
    if not bodies:
        print(f"FAIL {a.symbol} not found in {', '.join(a.files)}")
        return 1
    failed = False
    for path, body in bodies:
        print(f"{a.symbol} in {pathlib.Path(path).name}:")
        print("\n".join("    " + line.strip() for line in body))
        # A jmp is a tail call if it targets another function, or (object files)
        # carries a relocation, shown on the next line by objdump -r.
        calls = [l for i, l in enumerate(body) if re.search(r"\bcall", l)
                 or (re.search(r"\bjmp", l)
                     and (re.search(r"<(?!" + re.escape(a.symbol) + r"[+>])", l)
                          or (i + 1 < len(body) and re.search(r"IMAGE_REL|R_X86_64", body[i + 1]))))]
        expected = any(re.search(a.expect, l) for l in body)
        print(("ok   " if not calls else "FAIL ") + f"no call in {a.symbol}"
              + ("" if not calls else ": " + "; ".join(c.strip() for c in calls)))
        print(("ok   " if expected else "FAIL ") + f"{a.symbol} contains the inline access ({a.expect})")
        failed |= bool(calls) or not expected
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
