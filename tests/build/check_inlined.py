#!/usr/bin/env python3
"""Check that base's small utilities leave no function behind (F1.1, D19).

Run by the ctest "build.utility_inlined" in Debug and Development. It reads the
symbol table of an object file that uses the utilities (inline_check/
utility_inline.cpp): an out-of-line copy of ge::move, ge::forward, ... would
appear there as a symbol, and every use of it would be a call, even in Debug.
D19 requires ge::move and ge::forward to cost nothing in Debug; the others are
force-inlined too.

The tool is llvm-nm or nm (Itanium names, e.g. _ZN2ge4moveI...) or MSVC's
dumpbin (MSVC names, e.g. ??$move@...@ge@@...). The entry function must be
found, so an unreadable object cannot pass. Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--tool", required=True, help="llvm-nm, nm or dumpbin")
    ap.add_argument("--object", required=True)
    ap.add_argument("--functions", required=True, help="semicolon-separated names in namespace ge")
    ap.add_argument("--entry", default="ge_inline_check_entry")
    a = ap.parse_args()

    dumpbin = "dumpbin" in pathlib.Path(a.tool).name.lower()
    cmd = [a.tool, "/symbols", a.object] if dumpbin else [a.tool, a.object]
    result = subprocess.run(cmd, capture_output=True, text=True, check=False)
    symbols = result.stdout
    failed = False
    if result.returncode != 0 or a.entry not in symbols:
        print(result.stdout + result.stderr)
        print(f"FAIL could not read the symbols of {a.object} ({a.entry} not found)")
        failed = True

    for name in [f for f in a.functions.split(";") if f]:
        itanium = re.compile(rf"_ZN2ge{len(name)}{re.escape(name)}I")
        msvc = re.compile(rf"\?\?\${re.escape(name)}@\S*@ge@@")
        found = sorted(set(itanium.findall(symbols) + msvc.findall(symbols)))
        print(("FAIL " if found else "ok   ") + f"ge::{name} leaves no out-of-line copy"
              + (f" ({', '.join(found)})" if found else ""))
        failed |= bool(found)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
