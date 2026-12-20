#!/usr/bin/env python3
"""Check the Linux build policy on real build outputs (F0.2).

Run by the ctest "build.binary_policy" for every configuration:
  D12/R6  every binary has a GNU build ID
  D21     Profile/Shipping: DWARF split into <binary>.debug, linked back with
          .gnu_debuglink; the binary itself has no .debug_info
  D2      static build: no dynamic libstdc++ / libgcc_s
  D10     the CPU-check object in libge_base.a is native code (no LTO bitcode)
          and contains no VEX (AVX) or BMI/LZCNT/MOVBE instructions
  D22     Profile/Shipping with Clang: engine objects are LLVM bitcode (ThinLTO);
          Debug/Development: native objects
  R14     the mimalloc library defines no malloc/free/operator new (it must
          never override the system allocator)
Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys
import tempfile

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
    ap.add_argument("--base-lib", required=True)
    ap.add_argument("--test-main-lib", required=True)
    ap.add_argument("--objdump", required=True)
    ap.add_argument("--readelf", required=True)
    ap.add_argument("--static-libstdcxx", type=int, required=True)
    ap.add_argument("--clang", type=int, required=True)
    ap.add_argument("--mimalloc-lib", default="", help="libmimalloc*.a (omit when GE_ALLOCATOR=system)")
    ap.add_argument("--nm", default="nm")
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

    members = dict(archive_members(a.base_lib))
    cpu = [n for n in members if n.startswith("cpu_check")]
    check(len(cpu) == 1, "D10: libge_base contains the cpu_check object")
    if cpu:
        body = members[cpu[0]]
        check(not body.startswith(BITCODE_MAGIC), "D10: cpu_check object is native code, not LTO bitcode")
        with tempfile.TemporaryDirectory() as tmp:
            obj = pathlib.Path(tmp) / "cpu_check.o"
            obj.write_bytes(body)
            asm = run([a.objdump, "-d", "--no-show-raw-insn", str(obj)])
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

    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
