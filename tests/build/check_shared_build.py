#!/usr/bin/env python3
"""Check the Linux shared build (F0.3; D1, D13, R16).

Run by the ctest "build.shared_build" when GE_SHARED_LIBS is on. For each given
executable, its process is the executable plus every shared library it loads
from the build tree (DT_NEEDED, searched through its RUNPATH, recursively):
  D1/D13  each third-party library is defined in at most one ELF file of the
          process: each is static inside its owning module (D1), and ge_base
          re-exports {fmt} and Tracy; Shipping has no Tracy at all (F1.5)
  R16     the executable and every engine module (libge_*.so) define the global
          operator new/delete with default visibility, so one definition wins
          for the whole process, libstdc++.so included
Windows DLLs carry no symbol table (the symbols are in PDBs), so this check is
Linux only; the CMake structure that gives one copy is the same on both OSes.
Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys

# One symbol that only the library's own compiled code defines (never an inline
# or template instantiation, which may legitimately appear in many binaries).
MARKERS = {
    "{fmt}": re.compile(r"^_ZN3fmt3v\d+7vformat"),
    "mimalloc": re.compile(r"^mi_malloc$"),
    "Tracy": re.compile(r"^___tracy_emit_zone_begin$"),
    "SDL3": re.compile(r"^SDL_Init$"),
    "cpptrace": re.compile(r"^_ZN8cpptrace.*14generate_trace"),
    "libdwarf": re.compile(r"^dwarf_init_path$"),
}
# Libraries every checked process must contain, so a broken scan cannot pass.
REQUIRED = ("{fmt}", "mimalloc", "Tracy")
STRONG = set("TtDdBbRr")
NEW_DELETE = ("_Znwm", "_Znam", "_ZdlPv", "_ZdlPvm", "_ZnwmSt11align_val_t", "_ZdlPvSt11align_val_t")

failures = []


def check(ok, message):
    print(("ok   " if ok else "FAIL ") + message)
    if not ok:
        failures.append(message)


def run(cmd):
    result = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} failed:\n{result.stderr}")
    return result.stdout


def needed_in_build_tree(readelf, elf):
    """The DT_NEEDED libraries of elf found through its RUNPATH/RPATH."""
    dynamic = run([readelf, "-d", "-W", str(elf)])
    needed = re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", dynamic)
    paths = []
    for m in re.finditer(r"\((?:RUNPATH|RPATH)\)\s+Library (?:runpath|rpath): \[([^\]]*)\]", dynamic):
        paths += [p.replace("$ORIGIN", str(elf.parent)) for p in m.group(1).split(":") if p]
    found = []
    for name in needed:
        for directory in paths:
            candidate = pathlib.Path(directory) / name
            if candidate.is_file():
                found.append(candidate.resolve())
                break
    return found


def process_closure(readelf, executable):
    seen, todo = [], [pathlib.Path(executable).resolve()]
    while todo:
        elf = todo.pop()
        if elf in seen:
            continue
        seen.append(elf)
        todo += needed_in_build_tree(readelf, elf)
    return seen


def strong_symbols(nm, elf):
    names = set()
    for line in run([nm, "--defined-only", str(elf)]).splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[-2] in STRONG:
            names.add(parts[-1])
    return names


def exported_functions(readelf, elf):
    names = set()
    for line in run([readelf, "--dyn-syms", "-W", str(elf)]).splitlines():
        parts = line.split()
        # Num: Value Size Type Bind Vis Ndx Name
        if len(parts) >= 8 and parts[3] == "FUNC" and parts[4] in ("GLOBAL", "WEAK") \
                and parts[5] == "DEFAULT" and parts[6] != "UND":
            names.add(parts[7].split("@")[0])
    return names


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--readelf", required=True)
    ap.add_argument("--nm", required=True)
    ap.add_argument("--executable", action="append", required=True)
    ap.add_argument("--config", required=True)
    a = ap.parse_args()
    shipping = a.config == "Shipping"

    for executable in a.executable:
        closure = process_closure(a.readelf, executable)
        exe = closure[0]
        print(f"process {exe.name}: {', '.join(p.name for p in closure[1:]) or 'no build-tree libraries'}")
        symbols = {elf: strong_symbols(a.nm, elf) for elf in closure}

        for library, pattern in MARKERS.items():
            owners = [elf.name for elf in closure if any(pattern.match(s) for s in symbols[elf])]
            check(len(owners) <= 1, f"D1/D13: {exe.name}: one copy of {library} ({', '.join(owners) or 'none'})")
            if library == "Tracy" and shipping:
                check(not owners, f"F1.5: {exe.name}: no Tracy in Shipping")
            elif library in REQUIRED:
                check(len(owners) == 1, f"D1/D13: {exe.name}: {library} found")

        engine_modules = [elf for elf in closure[1:] if elf.name.startswith("libge_")]
        check(bool(engine_modules), f"D13: {exe.name} loads engine modules as shared libraries")
        for elf in [exe] + engine_modules:
            missing = [s for s in NEW_DELETE if s not in exported_functions(a.readelf, elf)]
            check(not missing, f"R16: {elf.name} exports operator new/delete with default visibility"
                               f"{' (missing ' + ', '.join(missing) + ')' if missing else ''}")

    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
