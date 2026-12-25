#!/usr/bin/env python3
"""Check that Profile and Shipping binaries carry no debug-only code (F0.9; D21, R24).

  Shipping  no Tracy, assert, debug-allocator or libdwarf symbols
  Profile   no assert or debug-allocator symbols (Profile checks exactly what
            Shipping checks; it keeps Tracy and in-process symbolization)

Positive controls keep the patterns honest: Debug and Development must show the
assert functions, every configuration but Shipping must show Tracy, and on Linux
every configuration but Shipping must show libdwarf in a binary that links
cpptrace. A family whose code does not exist yet has no control (the debug
allocator, F2.8: its code goes in namespace ge::memory_debug).

Symbols, local ones included:
  ELF (Linux)    from the binary's symbol table, read with llvm-nm or nm (-C);
                 Profile and Shipping keep it when their DWARF is split off (D21)
  PE (Windows)   from the PDB, read with llvm-pdbutil (publics, procedures and
                 data); the PDB next to the binary, else the path the binary records

Give every binary of the program: in the shared build that includes the engine's
own libraries (Tracy lives in ge_base). Exit 0 when clean, 1 on a finding, 2 on a
setup error. Standard library only, Python 3.10+ (D18).
"""

import argparse
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

CONFIGS = ("Debug", "Development", "Profile", "Shipping")


@dataclass
class Family:
    name: str
    pattern: re.Pattern          # matched against each symbol name (demangled or MSVC-mangled)
    forbidden_in: tuple          # configurations that must not contain it
    control_in: tuple = ()       # configurations that must contain it somewhere (positive control)
    elf_only: bool = False       # the code exists only in Linux builds
    control_needs: re.Pattern | None = None  # the control applies to binaries with this symbol only
    exclude: frozenset = field(default_factory=frozenset)


ASSERT_FUNCTIONS = "assert_failed|assert_failed_message|ensure_failed|ensure_failed_message"

FAMILIES = [
    # Tracy's C API (___tracy_*) and its C++ code (namespace tracy).
    Family("Tracy", re.compile(r"^___tracy_|\btracy::|@tracy@@"),
           forbidden_in=("Shipping",), control_in=("Debug", "Development", "Profile")),
    # The failure paths of GE_ASSERT, GE_VERIFY and GE_ENSURE (ge/base/Assert.h).
    # Not fatal_error (fatal errors exist in every build), nor the hook setters
    # (set_assert_hooks and the like), which every build keeps so os and the test
    # harness can call them.
    Family("assert", re.compile(
        rf"\bge::detail::({ASSERT_FUNCTIONS})\b|^\?\$?({ASSERT_FUNCTIONS})@.*@detail@ge@@"),
           forbidden_in=("Profile", "Shipping"), control_in=("Debug", "Development")),
    # F2.8 debug features (leak report, guard pages, fill patterns): Debug and
    # Development only. Not written yet, so there is no positive control.
    Family("debug allocator", re.compile(r"\bge::memory_debug::|@memory_debug@ge@@"),
           forbidden_in=("Profile", "Shipping")),
    # libdwarf (LGPL-2.1) never reaches a Shipping binary (R24). Its API is
    # dwarf_*, its internals _dwarf_*; libgcc's unwinder defines dwarf_reg_size_table.
    Family("libdwarf", re.compile(r"^_?dwarf_"), forbidden_in=("Shipping",),
           control_in=("Debug", "Development", "Profile"), elf_only=True,
           control_needs=re.compile(r"\bcpptrace::"), exclude=frozenset({"dwarf_reg_size_table"})),
]


class SetupError(Exception):
    pass


def run(cmd):
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, errors="replace", check=False)
    except OSError as e:
        raise SetupError(f"cannot run {cmd[0]}: {e}") from e
    if result.returncode != 0:
        raise SetupError(f"{' '.join(map(str, cmd))} failed:\n{result.stderr.strip()}")
    return result.stdout


def elf_symbols(path, nm):
    names = set()
    for flags in (["-C"], ["-C", "-D"]):   # the symbol table, else the dynamic one
        for line in run([nm, *flags, str(path)]).splitlines():
            # "<address> <type> <name>" or "<type> <name>"; a demangled name has spaces.
            m = re.match(r"^(?:[0-9a-fA-F]+\s+)?[A-Za-z?-]\s+(.+)$", line.strip())
            if m:
                names.add(m.group(1).split("@")[0] if "(" not in m.group(1) else m.group(1))
        if names:
            break
    return names


def pdb_of(path):
    """The PDB next to the binary, else the one its CodeView record names."""
    sibling = path.with_suffix(".pdb")
    if sibling.is_file():
        return sibling
    data = path.read_bytes()
    at = data.find(b"RSDS")
    if at != -1:
        end = data.find(b"\0", at + 24)
        recorded = Path(data[at + 24:end].decode("utf-8", "replace"))
        if recorded.is_file():
            return recorded
        if (path.parent / recorded.name).is_file():
            return path.parent / recorded.name
    raise SetupError(f"{path}: no PDB found (looked for {sibling.name} and the recorded path)")


# The pdbutil records that name code or data in the image.
PDB_RECORDS = re.compile(r"\b(S_PUB32|S_GPROC32|S_LPROC32|S_GPROC32_ID|S_LPROC32_ID|S_GDATA32|S_LDATA32|"
                         r"S_GTHREAD32|S_LTHREAD32)\b[^`]*`([^`]+)`")


def pe_symbols(path, pdbutil):
    if not pdbutil:
        raise SetupError(f"{path}: a PE binary needs --pdbutil (llvm-pdbutil)")
    pdb = pdb_of(path)
    out = run([pdbutil, "dump", "--publics", "--symbols", str(pdb)])
    return {m.group(2) for m in PDB_RECORDS.finditer(out)}


def symbols(path, nm, pdbutil):
    head = path.read_bytes()[:4]
    if head == b"\x7fELF":
        return "elf", elf_symbols(path, nm)
    if head[:2] == b"MZ":
        return "pe", pe_symbols(path, pdbutil)
    raise SetupError(f"{path}: neither ELF nor PE")


def find_tool(names):
    for name in names:
        found = shutil.which(name)
        if found:
            return found
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Fail if a Shipping binary contains Tracy, assert, debug-allocator or libdwarf "
                    "symbols, or a Profile binary contains assert or debug-allocator symbols (D21, R24).",
        epilog="Exit 0 when clean, 1 on a finding, 2 on a setup error.")
    ap.add_argument("--config", required=True, choices=CONFIGS)
    ap.add_argument("--nm", help="llvm-nm or nm, for ELF binaries (default: from PATH)")
    ap.add_argument("--pdbutil", help="llvm-pdbutil, for PE binaries (default: from PATH)")
    ap.add_argument("binaries", nargs="+", type=Path, help="executables and the engine's shared libraries")
    a = ap.parse_args(argv)
    nm = a.nm or find_tool(["llvm-nm-22", "llvm-nm", "nm"])
    pdbutil = a.pdbutil or find_tool(["llvm-pdbutil-22", "llvm-pdbutil"])

    failures = []

    def check(ok, message):
        print(("ok   " if ok else "FAIL ") + message)
        if not ok:
            failures.append(message)

    try:
        listed = []
        for path in a.binaries:
            if not path.is_file():
                raise SetupError(f"{path}: not found")
            kind, names = symbols(path, nm, pdbutil)
            if not names:
                raise SetupError(f"{path}: no symbols read")
            listed.append((path, kind, names))
            print(f"read {len(names)} symbols from {path.name} ({kind})")
    except SetupError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2

    print(f"config {a.config}")
    for family in FAMILIES:
        present = {}
        for path, kind, names in listed:
            if family.elf_only and kind != "elf":
                continue
            hits = sorted(n for n in names if n not in family.exclude and family.pattern.search(n))
            present[path] = hits
        if a.config in family.forbidden_in:
            for path, hits in present.items():
                check(not hits, f"{a.config}: {path.name} has no {family.name} symbols {hits[:5] or ''}")
        elif a.config in family.control_in:
            relevant = [p for p, k, names in listed if p in present
                        and (family.control_needs is None or any(family.control_needs.search(n) for n in names))]
            if relevant:
                check(any(present[p] for p in relevant),
                      f"{a.config}: {family.name} symbols found (positive control, "
                      f"{', '.join(p.name for p in relevant)})")
    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
