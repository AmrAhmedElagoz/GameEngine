#!/usr/bin/env python3
"""Check the Linux build policy on real build outputs (F0.2).

Run by the ctest "build.binary_policy" for every configuration:
  D12/R6  every binary has a GNU build ID
  D21     Profile/Shipping: DWARF split into <binary>.debug, linked back with
          .gnu_debuglink; the binary itself has no .debug_info
  D2      static build: no dynamic libstdc++ / libgcc_s
  D10     ge_base keeps the CPU-check object (a member of libge_base.a, or an
          exported symbol of libge_base.so in the shared build); the object is
          native code (no LTO bitcode) with no VEX (AVX) or BMI/LZCNT/MOVBE
          instructions
  D22     Profile/Shipping with Clang: engine objects are LLVM bitcode (ThinLTO);
          Debug/Development: native objects
  R14     the mimalloc library defines no malloc/free/operator new (it must
          never override the system allocator)
  F1.5    Shipping: no Tracy symbol in the binary (2.1: "Tracy symbols in
          Shipping: none"); the other configurations have them (positive control)
  R24     Shipping: no libdwarf (LGPL-2.1) code in a binary that links cpptrace;
          the other configurations have it (positive control)
  F5.14   the unwinder that os's crash capture uses (libgcc's, linked statically or
          libgcc_s.so.1) finds unwind tables through _dl_find_object, which takes no
          lock; a libgcc built without it falls back to dl_iterate_phdr, which takes
          the loader lock and would make the crash capture unsafe in a signal handler
Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys

BITCODE_MAGIC = b"BC\xc0\xde"
# Instructions the D10 check must never contain: any VEX/EVEX-encoded mnemonic
# (they all start with 'v' in AT&T and Intel syntax) plus the non-VEX v3 ones.
FORBIDDEN_V3 = {
    "andn", "bextr", "blsi", "blsmsk", "blsr", "bzhi", "mulx", "pdep", "pext",
    "rorx", "sarx", "shlx", "shrx", "lzcnt", "tzcnt", "movbe",
}

failures = []


def check(ok, message):
    print(("ok   " if ok else "FAIL ") + message)
    if not ok:
        failures.append(message)


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=False).stdout


def archive_members(path):
    """Yield (name, bytes) for each member of a System V / GNU ar archive."""
    data = pathlib.Path(path).read_bytes()
    if not data.startswith(b"!<arch>\n"):
        raise SystemExit(f"{path}: not an ar archive")
    pos, names = 8, b""
    while pos + 60 <= len(data):
        header = data[pos:pos + 60]
        name = header[:16].decode().strip()
        size = int(header[48:58].decode().strip())
        body = data[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)
        if name == "//":            # GNU long-name table
            names = body
            continue
        if name in ("/", "/SYM64/"):  # symbol tables
            continue
        if name.startswith("/") and name[1:].isdigit():
            start = int(name[1:])
            name = names[start:names.index(b"/\n", start)].decode()
        yield name.rstrip("/"), body


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--config", required=True)
    ap.add_argument("--binary", required=True)
    ap.add_argument("--base-lib", required=True, help="libge_base.a, or libge_base.so in the shared build")
    ap.add_argument("--cpu-check-obj", required=True, help="the cpu_check object of ge_base_baseline")
    ap.add_argument("--test-main-lib", required=True)
    ap.add_argument("--objdump", required=True)
    ap.add_argument("--readelf", required=True)
    ap.add_argument("--static-libstdcxx", type=int, required=True)
    ap.add_argument("--clang", type=int, required=True)
    ap.add_argument("--mimalloc-lib", default="", help="libmimalloc*.a (omit when GE_ALLOCATOR=system)")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("--cpptrace-binary", default="", help="an executable that links cpptrace")
    ap.add_argument("--unwinder-binary", default="", help="an executable that links ge_os's stack walk")
    ap.add_argument("--unwinder-lib", default="", help="libge_os.a, or libge_os.so in the shared build")
    a = ap.parse_args()
    release = a.config in ("Profile", "Shipping")
    binary = pathlib.Path(a.binary)
    print(f"config {a.config}, binary {binary.name}")

    notes = run([a.readelf, "-n", str(binary)])
    check("Build ID" in notes, "D12: binary has a GNU build ID")

    sections = run([a.readelf, "-S", "-W", str(binary)])
    if release:
        debug = pathlib.Path(str(binary) + ".debug")
        check(".gnu_debuglink" in sections, "D21: binary has a .gnu_debuglink section")
        check(".debug_info" not in sections, "D21: binary carries no .debug_info")
        check(debug.is_file() and ".debug_info" in run([a.readelf, "-S", "-W", str(debug)]),
              f"D21: {debug.name} exists and holds the DWARF")
    else:
        check(".debug_info" in sections, "D21: Debug/Development binary has (split) debug info")

    if a.static_libstdcxx:
        dynamic = run([a.readelf, "-d", str(binary)])
        needed = re.findall(r"Shared library: \[([^\]]+)\]", dynamic)
        check(not any(n.startswith(("libstdc++", "libgcc_s")) for n in needed),
              f"D2: no dynamic libstdc++/libgcc_s (needs: {', '.join(needed)})")

    base = pathlib.Path(a.base_lib)
    if base.read_bytes()[:8] == b"!<arch>\n":
        members = dict(archive_members(base))
        cpu = [n for n in members if n.startswith("cpu_check")]
        check(len(cpu) == 1, "D10: libge_base.a contains the cpu_check object")
        if cpu:
            check(members[cpu[0]] == pathlib.Path(a.cpu_check_obj).read_bytes(),
                  "D10: that member is the checked cpu_check object")
    else:
        dynsym = run([a.readelf, "--dyn-syms", "-W", str(base)])
        check(re.search(r"GLOBAL\s+DEFAULT\s+\d+\s+ge_cpu_check_passed$", dynsym, re.M) is not None,
              f"D10: {base.name} exports ge_cpu_check_passed (the executables' anchor)")

    body = pathlib.Path(a.cpu_check_obj).read_bytes()
    check(not body.startswith(BITCODE_MAGIC), "D10: cpu_check object is native code, not LTO bitcode")
    asm = run([a.objdump, "-d", "--no-show-raw-insn", a.cpu_check_obj])
    bad = set()
    for line in asm.splitlines():
        parts = line.split("\t")
        if len(parts) >= 2 and re.match(r"^\s*[0-9a-f]+:$", parts[0]):
            mnemonic = parts[1].split()[0] if parts[1].split() else ""
            if mnemonic.startswith("v") or mnemonic in FORBIDDEN_V3:
                bad.add(mnemonic)
    check(asm.strip() != "", "D10: cpu_check object disassembles")
    check(not bad, f"D10: cpu_check uses only baseline x86-64 instructions {sorted(bad) or ''}")

    if a.clang:
        test_main = list(archive_members(a.test_main_lib))
        bitcode = [n for n, b in test_main if b.startswith(BITCODE_MAGIC)]
        if release:
            check(test_main and len(bitcode) == len(test_main), "D22: Profile/Shipping objects are ThinLTO bitcode")
        else:
            check(not bitcode, "D22: Debug/Development objects are native (no LTO)")

    if a.mimalloc_lib:
        check(pathlib.Path(a.mimalloc_lib).is_file(), f"R14: {a.mimalloc_lib} was built")
        # LLVM nm reads both native objects and ThinLTO bitcode.
        out = run([a.nm, "--defined-only", "--extern-only", a.mimalloc_lib])
        defined = {line.split()[-1] for line in out.splitlines() if len(line.split()) >= 2}
        forbidden = {"malloc", "free", "calloc", "realloc", "_Znwm", "_ZdlPv"} & defined
        check(bool(defined), "R14: mimalloc library symbols readable")
        check(not forbidden, f"R14: mimalloc defines no malloc/free/operator new {sorted(forbidden) or ''}")

    # All symbols, local ones included (LTO may internalize them; .symtab keeps
    # the names). Tracy's C API is ___tracy_*, its C++ code is in namespace tracy
    # (mangled _ZN5tracy / _ZNK5tracy, or N5tracy inside a nested name). In the
    # shared build Tracy lives in libge_base.so, which is checked instead.
    tracy_target = binary if base.read_bytes()[:8] == b"!<arch>\n" else base
    out = run([a.nm, str(tracy_target)])
    names = [line.split()[-1] for line in out.splitlines() if len(line.split()) >= 2]
    tracy = sorted(n for n in names if n.startswith("___tracy_") or "5tracy" in n)
    check(any(n.startswith("ge_cpu_check") for n in names),
          f"F1.5: symbols of {tracy_target.name} readable (ge_cpu_check_passed found)")
    if a.config == "Shipping":
        check(not tracy, f"F1.5: Shipping has no Tracy symbols {tracy[:5] or ''}")
    else:
        check(any(n.startswith("___tracy_") for n in tracy),
              f"F1.5: {a.config} links Tracy (positive control)")

    if a.cpptrace_binary:
        # All symbols, local ones included: with LTO, libdwarf's functions may be
        # internalized but keep their names in .symtab.
        out = run([a.nm, a.cpptrace_binary])
        names = [line.split()[-1] for line in out.splitlines() if len(line.split()) >= 2]
        check(any("cpptrace" in n for n in names), "R24: cpptrace symbols readable in the cpptrace binary")
        # libdwarf's API is dwarf_*, its internals _dwarf_*. libgcc's unwinder
        # (not libdwarf) defines dwarf_reg_size_table.
        dwarf = sorted(n for n in names if n.startswith(("dwarf_", "_dwarf_"))
                       and n != "dwarf_reg_size_table")
        if a.config == "Shipping":
            check(not dwarf, f"R24: Shipping links no libdwarf {dwarf[:5] or ''}")
        else:
            check(bool(dwarf), "R24: non-Shipping configurations link libdwarf (positive control)")

    if a.unwinder_binary:
        # LLVM nm reads native objects, ThinLTO bitcode and shared libraries, but not
        # GCC's LTO objects: for those, the linked binary has to do.
        def symbol_names(path):
            out = run([a.nm, path])
            return {line.split()[-1].split("@")[0] for line in out.splitlines() if len(line.split()) >= 2}
        names = symbol_names(a.unwinder_lib) if a.unwinder_lib else set()
        if "_Unwind_Backtrace" not in names:
            names |= symbol_names(a.unwinder_binary)
        check("_Unwind_Backtrace" in names, "F5.14: ge_os calls _Unwind_Backtrace (positive control)")
        dynamic = run([a.readelf, "-d", a.unwinder_binary])
        needed = re.findall(r"Shared library: \[([^\]]+)\]", dynamic)
        if not any(n.startswith("libgcc_s") for n in needed):
            # libgcc linked statically: the binary itself imports _dl_find_object.
            imports = run([a.readelf, "--dyn-syms", "-W", a.unwinder_binary])
            check("_dl_find_object" in imports,
                  "F5.14: the statically linked unwinder finds unwind tables with _dl_find_object")
        else:
            # The libgcc_s.so.1 this binary loads.
            listing = run(["ldd", a.unwinder_binary])
            found = re.search(r"libgcc_s\.so\.1 => (\S+)", listing)
            check(found is not None, "F5.14: ldd finds the libgcc_s.so.1 the binary loads")
            if found:
                imports = run([a.readelf, "--dyn-syms", "-W", found.group(1)])
                check("_dl_find_object" in imports,
                      f"F5.14: {found.group(1)} finds unwind tables with _dl_find_object")

    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
