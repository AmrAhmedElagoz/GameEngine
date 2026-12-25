#!/usr/bin/env python3
"""Temporary D19 header policy and "no OS macros in base" check (F1.1).

Run by the ctest "build.header_policy". It stands in for scripts/check_source.py
(F0.9, D19, D24), which replaces it:
  D19  base's public headers include only the core set: <cstddef>, <cstdint>,
       <cstring>, <type_traits>, <new>, <initializer_list>, <limits>, <atomic>,
       <fmt/base.h>, <tracy/TracyC.h> (R17: it includes only <stddef.h>,
       <stdint.h> and two macro headers of Tracy's), and engine headers ("ge/...")
  base no OS macros in any base source (_WIN32, __linux__, ...), except the
       D10 CPU check, baseline/cpu_check.cpp (R18)
Comments are ignored. Standard library only (D18).
"""

import argparse
import pathlib
import re
import sys

ALLOWED_SYSTEM = {
    "cstddef", "cstdint", "cstring", "type_traits", "new", "initializer_list",
    "limits", "atomic", "fmt/base.h", "tracy/TracyC.h",
}
# Opt-in heavy headers (D19) and what each may add. HashMap.h (F3.3, D6) is included
# only where a hash container is used, never by another public base header.
OPT_IN = {
    "ge/base/HashMap.h": {"ankerl/unordered_dense.h", "algorithm", "concepts", "utility"},
}
OS_MACROS = re.compile(
    r"\b(_WIN32|_WIN64|__CYGWIN__|__linux__|__linux|__unix__|__unix|__APPLE__|__MACH__|"
    r"__ANDROID__|__FreeBSD__|__gnu_linux__|GE_PLATFORM_[A-Z_]+)\b")
OS_MACRO_EXCEPTIONS = {"baseline/cpu_check.cpp"}  # R18
INCLUDE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)

failures = []


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--base-dir", required=True, help="engine/core/base")
    a = ap.parse_args()
    base = pathlib.Path(a.base_dir)

    # Public headers: include/ and the per-ABI accessor headers (abi/*/include/).
    roots = [base / "include"] + sorted((base / "abi").glob("*/include"))
    headers = [(root, h) for root in roots for h in sorted(root.rglob("*.h"))]
    for root, header in headers:
        rel = header.relative_to(root).as_posix()
        allowed = ALLOWED_SYSTEM | OPT_IN.get(rel, set())
        for kind, name in INCLUDE.findall(strip_comments(header.read_text(encoding="utf-8"))):
            if kind == "<" and name not in allowed:
                failures.append(f"D19: {rel} includes <{name}>, which core headers may not")
            if kind == '"' and not name.startswith("ge/"):
                failures.append(f'D19: {rel} includes "{name}"; engine headers are included as "ge/..."')

    sources = sorted(p for p in base.rglob("*") if p.suffix in (".h", ".hpp", ".cpp", ".c"))
    for source in sources:
        rel = source.relative_to(base).as_posix()
        if rel in OS_MACRO_EXCEPTIONS:
            continue
        found = sorted(set(OS_MACROS.findall(strip_comments(source.read_text(encoding="utf-8")))))
        if found:
            failures.append(f"base has no OS macros: {rel} uses {', '.join(found)}")

    print(f"checked {len(headers)} public headers and {len(sources)} sources in {base}")
    for failure in failures:
        print("FAIL " + failure)
    if not failures:
        print("ok   D19 includes and no OS macros in base")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
