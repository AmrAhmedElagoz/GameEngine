#!/usr/bin/env python3
"""Guard the out-of-line per-fiber accessor's opacity (F1.6, R15).

Run by the ctest "build.fiber_context_call_opaque". ge_fiber_context_get / _set
are safe only while callers cannot see inside them: they are GE_NOINLINE and
compiled without LTO (NO_LTO_SOURCES, nolto/FiberContextCalls.cpp). Checks:
  1. every object of ge_base_nolto is native machine code: ELF without GCC LTO
     sections, or COFF for x86-64; not LLVM bitcode (ThinLTO), not a GCC LTO
     object and not an MSVC /GL object;
  2. with --binary: the probe ge_test_out_of_line_read
     (tests/unit/base/fiber_context_test.cpp) calls or tail-jumps to
     ge_fiber_context_get, i.e. the call was not inlined, in the linked binary
     (Linux, every configuration) or its objects (clang-cl, Debug/Development;
     there the target is read from the relocation, objdump -r).
Standard library only (D18).
"""

import argparse
import pathlib
import re
import subprocess
import sys

ELF = b"\x7fELF"
COFF_X64 = b"\x64\x86"          # IMAGE_FILE_MACHINE_AMD64, little endian
BITCODE = (b"BC\xc0\xde", b"\xde\xc0\x17\x0b")   # raw and wrapped LLVM bitcode
MSVC_LTCG = b"\x00\x00\xff\xff"  # ANON_OBJECT_HEADER: a /GL (LTCG) object


def object_kind(path):
    data = pathlib.Path(path).read_bytes()
    head = data[:4]
    if head.startswith(ELF):
        # GCC's LTO objects are ELF too, carrying GIMPLE in .gnu.lto_* sections.
        return "GCC LTO object" if b".gnu.lto_" in data else "native"
    if head[:2] == COFF_X64:
        return "native"
    if head in BITCODE:
        return "LLVM bitcode"
    if head == MSVC_LTCG:
        return "MSVC /GL object"
    return f"unknown ({head.hex()})"


def disassemble(objdump, symbol, path):
    flag = "--disassemble=" if pathlib.Path(objdump).name == "objdump" else "--disassemble-symbols="
    out = subprocess.run([objdump, "-d", "-r", "--no-show-raw-insn", flag + symbol, str(path)],
                         capture_output=True, text=True, check=False).stdout
    lines, inside = [], False
    for line in out.splitlines():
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
    ap.add_argument("--nolto-objects", nargs="+", required=True)
    ap.add_argument("--objdump")
    ap.add_argument("--binary", nargs="*", default=[], help="linked binary, or the test's objects")
    ap.add_argument("--caller", default="ge_test_out_of_line_read")
    ap.add_argument("--callee", default="ge_fiber_context_get")
    a = ap.parse_args()
    failed = False

    for obj in a.nolto_objects:
        kind = object_kind(obj)
        ok = kind == "native"
        print(("ok   " if ok else "FAIL ") + f"{pathlib.Path(obj).name} is native code, outside LTO ({kind})")
        failed |= not ok

    if a.binary:
        bodies = [(f, disassemble(a.objdump, a.caller, f)) for f in a.binary]
        bodies = [(f, b) for f, b in bodies if b]
        if not bodies:
            print(f"FAIL {a.caller} not found in {', '.join(a.binary)}")
            return 1
        for path, body in bodies:
            print(f"{a.caller} in {pathlib.Path(path).name}:")
            print("\n".join("    " + line.strip() for line in body))
            # In a linked binary the target is named on the instruction line; in
            # an object file (COFF) it is the relocation on the next line (-r).
            # Also through a DLL's import table: __imp_<callee> (shared build).
            names_callee = re.compile(rf"<{re.escape(a.callee)}(@plt)?>|(?:\b|__imp_){re.escape(a.callee)}\b")
            calls = [l for i, l in enumerate(body) if re.search(r"\b(call|jmp)", l)
                     and (names_callee.search(l)
                          or (i + 1 < len(body) and "R_X86_64" not in l and "IMAGE_REL" in body[i + 1]
                              and names_callee.search(body[i + 1])))]
            ok = bool(calls)
            print(("ok   " if ok else "FAIL ") + f"{a.caller} calls {a.callee} (not inlined)")
            failed |= not ok
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
