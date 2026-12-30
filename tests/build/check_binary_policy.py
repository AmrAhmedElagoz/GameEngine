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
  D11     static build with mimalloc: outside mimalloc's own functions, mimalloc's
          thread-locals are read only through the engine's patch
          (third_party/patches/mimalloc): one asm volatile access, which the linker
          leaves as "mov $OFFSET,%reg" immediately followed by "mov %fs:(%reg),...".
          base's heap entry points are inlined into their callers with mimalloc's
          fast path (ge/base/Allocator.h), so any code may read them, including a job
          that moves to another thread at wait(); a read the compiler generated
          itself could be merged or reused on the wrong thread. With Clang in
          Profile and Shipping, some code outside mimalloc must read them that way
          (the inlining happened, and the check sees it)
  F5.14   the unwinder that os's crash capture uses (libgcc's, linked statically or
          libgcc_s.so.1) finds unwind tables through _dl_find_object, which takes no
          lock; a libgcc built without it falls back to dl_iterate_phdr, which takes
          the loader lock and would make the crash capture unsafe in a signal handler
  D10     -fno-math-errno: ge_probe_sqrt in ge_codegen_probe (tests/build/
          codegen_probe.cpp) is a sqrtsd and never calls or jumps to the library's
          sqrt (not with GCC in Debug, which calls it at -O0 whatever the flag)
  R11     frame pointers: ge_probe_non_leaf sets up %rbp; with Clang, so does the
          leaf ge_probe_leaf (GCC builds no frame in a leaf that needs no stack)
  D10     -ffp-contract=off: ge_probe_fma (a * b + c) has a multiply and an add and
          no fused multiply-add instruction
  R32     every binary that holds fcontext's jump (jump_fcontext) is not marked as
          supporting CET shadow stacks (no SHSTK in its GNU property note): the jump
          does not switch them, so a process with shadow stacks on would fault at the
          first fiber switch. Ubuntu's GCC marks objects by default
          (-fcf-protection=full); the fcontext files are assembled with
          -fcf-protection=branch, which drops the mark from whatever links them
  U10     Profile/Shipping: no path of the source tree in the test binary, whose
          __FILE__ strings are relative to it (-fmacro-prefix-map); in Shipping the
          same for the binary that links os, whose stack trace wrapper keeps its full
          path in the other configurations
Tracy and libdwarf in Shipping (F1.5, R24) are checked by scripts/check_symbols.py
(ctest "build.symbol_policy"), on both OSes.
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


# What compilers append to a function's name when they clone or split it.
CLONE_SUFFIX = re.compile(r"(\.(llvm|cold|constprop|isra|part|lto_priv)(\.\d+)?)+$")


def check_mimalloc_tls_readers(a, inlined_expected):
    """D11: outside mimalloc, mimalloc's thread-locals are read only through the patch.

    In an executable, x86-64 TLS is local-exec or initial-exec relaxed to it: a variable
    is at %fs:(st_value - the TLS block's size rounded up to its alignment), either
    inside the %fs access or loaded into a register just before it. GNU objdump prints
    that offset as an unsigned 64-bit hex number (0xfffffffffffffd68), llvm-objdump as
    a signed one (-0x298); CMake picks llvm-objdump when the compiler's directory has
    it (CI), GNU's otherwise, so both forms are matched.

    The patched accessor is "mov $OFFSET,%reg" with "mov %fs:(%reg),..." as the very
    next instruction (one asm statement; the linker relaxes its GOT load to the
    constant). Every other access to an offset (%fs:OFFSET, a register loaded with
    the offset and used later, or the offset added to a thread-pointer read) is code
    the compiler generated, and allowed only inside mimalloc's own functions. A
    compiler can emit the same adjacent pair itself; that access is safe too (it
    reads %fs in the instruction). Built against the unpatched header (2026-12-26,
    Clang Shipping), the inlined allocations also brought direct %fs:OFFSET reads,
    which fail the check: that is how an unpatched mimalloc shows."""
    segments = run([a.readelf, "-lW", a.binary])
    tls = re.search(r"^\s*TLS\s+\S+\s+\S+\s+\S+\s+\S+\s+(0x[0-9a-f]+)\s+\S+\s+(0x[0-9a-f]+)", segments, re.M)
    check(tls is not None, "D11: the test binary has a TLS segment")
    if tls is None:
        return
    memsz, align = int(tls.group(1), 16), int(tls.group(2), 16)
    block = (memsz + align - 1) // align * align
    symbols = run([a.readelf, "-sW", a.binary])
    offsets = set()
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) >= 8 and fields[3] == "TLS" and fields[7].startswith(("__mi_", "_mi_")):
            offset = int(fields[1], 16) - block
            offsets.add(f"0x{offset & 0xFFFFFFFFFFFFFFFF:x}")                     # GNU objdump
            offsets.add(f"-0x{-offset:x}" if offset < 0 else f"0x{offset:x}")  # llvm-objdump
    check(bool(offsets), "D11: mimalloc's thread-locals found in the test binary")
    if not offsets:
        return
    # LLVM nm lists local (static) functions too, from native objects and bitcode.
    listing = run([a.nm, a.mimalloc_lib])
    mimalloc_functions = {CLONE_SUFFIX.sub("", line.split()[-1]) for line in listing.splitlines()
                          if len(line.split()) >= 2 and line.split()[-2] in ("t", "T", "W")}
    check(bool(mimalloc_functions), "D11: mimalloc's functions listed")

    direct = re.compile(r"%fs:(-?0x[0-9a-f]+)\b")
    load = re.compile(r"\bmov[a-z]*\s+\$(-?0x[0-9a-f]+),\s*%(\w+)")
    thread_pointer_read = re.compile(r"%fs:0(x0)?,")
    instruction = re.compile(r"^\s*[0-9a-f]+:\s")
    own, patched, unpatched = set(), set(), set()
    function, pending, thread_pointer, previous = None, {}, 0, None
    for line in run([a.objdump, "-d", "--no-show-raw-insn", a.binary]).splitlines():
        header = re.match(r"^[0-9a-f]+ <(.+)>:$", line)
        if header:
            function, pending, thread_pointer, previous = header.group(1), {}, 0, None
            continue
        if function is None or not instruction.match(line):
            continue
        kind = None
        if thread_pointer_read.search(line):
            thread_pointer = 4
        found = direct.search(line)
        if found and found.group(1) in offsets:
            kind = "compiler"
        for reg in list(pending):
            if f"%fs:(%{reg})" in line:
                kind = kind or ("patch" if previous == reg else "compiler")
            elif thread_pointer and re.search(rf"\badd[a-z]*\s+%{reg},", line):
                kind = "compiler"
            pending[reg] -= 1
            if pending[reg] == 0:
                del pending[reg]
        loaded = load.search(line)
        previous = None
        if loaded and loaded.group(1) in offsets:
            pending[loaded.group(2)] = 4
            previous = loaded.group(2)
        if thread_pointer and not thread_pointer_read.search(line):
            thread_pointer -= 1
        if kind is None:
            continue
        if CLONE_SUFFIX.sub("", function) in mimalloc_functions:
            own.add(function)
        elif kind == "patch":
            patched.add(function)
        else:
            unpatched.add(function)
    check(bool(own), "D11: mimalloc's own functions read its thread-locals (positive control)")
    check(not unpatched, f"D11: outside mimalloc, its thread-locals are read only through the patch "
                         f"{sorted(unpatched)[:5] or ''}")
    if inlined_expected:
        check(bool(patched), "D11: code outside mimalloc reads them in the patched form (positive control: "
                             "the heap is inlined, and the check sees the access)")


def disassemble(objdump, binary, symbol):
    """The instructions of one function, from GNU objdump or llvm-objdump."""
    flag = "--disassemble-symbols=" if "llvm" in pathlib.Path(objdump).name else "--disassemble="
    lines, inside = [], False
    for line in run([objdump, "-d", "--no-show-raw-insn", flag + symbol, binary]).splitlines():
        if re.match(rf"^[0-9a-f]+ <{re.escape(symbol)}>:", line):
            inside = True
        elif inside:
            if not line.strip() or re.match(r"^[0-9a-f]+ <", line):
                break
            lines.append(line.strip())
    return lines


# Both disassemblers: GNU "push   %rbp" / "mov    %rsp,%rbp", llvm "pushq %rbp" /
# "movq %rsp, %rbp".
FRAME_PUSH = re.compile(r"\bpushq?\s+%rbp\b")
FRAME_SET = re.compile(r"\bmovq?\s+%rsp,\s*%rbp\b")


def check_codegen_probe(a):
    gcc_debug = not a.clang and a.config == "Debug"
    body = disassemble(a.objdump, a.codegen_probe, "ge_probe_sqrt")
    check(bool(body), "D10: ge_probe_sqrt found in ge_codegen_probe")
    if body and not gcc_debug:
        sqrt = [l for l in body if re.search(r"\bv?sqrtsd\b", l)]
        # A call or any jump to the library's sqrt (sqrt@plt, __sqrt, ...): with
        # math-errno on, Clang keeps the sqrtsd and tail-jumps to the library for
        # negative inputs (jb sqrt@plt). Other calls are allowed (TSan's
        # __tsan_func_entry and __tsan_func_exit).
        calls = [l for l in body if re.search(r"\b(call|j[a-z]+)\s", l)
                 and re.search(r"<(?!ge_probe_sqrt[+>])[^>]*sqrt", l)]
        check(bool(sqrt) and not calls,
              f"D10: -fno-math-errno: std::sqrt is a sqrtsd, never the library's sqrt {calls or ''}")
        if not sqrt or calls:
            print("\n".join("    " + l for l in body))
    body = disassemble(a.objdump, a.codegen_probe, "ge_probe_fma")
    check(bool(body), "D10: ge_probe_fma found in ge_codegen_probe")
    if body:
        fused = [l for l in body if re.search(r"\bv?f(n)?m(add|sub)", l)]
        separate = any(re.search(r"\bv?mulsd\b", l) for l in body) and any(re.search(r"\bv?addsd\b", l) for l in body)
        check(separate and not fused,
              f"D10: -ffp-contract=off: a * b + c is a mulsd and an addsd, never fused {fused or ''}")
        if not separate or fused:
            print("\n".join("    " + l for l in body))
    for symbol, required in (("ge_probe_non_leaf", True), ("ge_probe_leaf", bool(a.clang))):
        body = disassemble(a.objdump, a.codegen_probe, symbol)
        check(bool(body), f"R11: {symbol} found in ge_codegen_probe")
        if body and required:
            framed = any(FRAME_PUSH.search(l) for l in body) and any(FRAME_SET.search(l) for l in body)
            check(framed, f"R11: {symbol} sets up a frame pointer (push %rbp; mov %rsp,%rbp)")
            if not framed:
                print("\n".join("    " + l for l in body))


def check_no_shadow_stack(a, binary):
    """R32: a binary holding fcontext's jump must not claim CET shadow-stack support."""
    symbols = run([a.nm, str(binary)])
    holds = re.search(r"\sjump_fcontext$", symbols, re.M) is not None
    check(holds, f"R32: {binary.name} holds jump_fcontext (positive control)")
    notes = run([a.readelf, "-n", "-W", str(binary)])
    features = re.findall(r"x86 feature: ([A-Z0-9_]+(?:, [A-Z0-9_]+)*)", notes)
    shstk = [f for f in features if "SHSTK" in f]
    check(not shstk, f"R32: {binary.name} is not marked shadow-stack compatible "
                     f"(x86 feature: {'; '.join(f.strip() for f in features) or 'no mark'})")


def check_no_source_paths(binary, source_dir):
    """U10: __FILE__ holds paths relative to the source tree, never the build machine's.

    Only for binaries whose debug info is split off (D21), which keeps full paths on
    purpose. A build folder inside the tree is allowed: the shared build's RUNPATH."""
    data = binary.read_bytes()
    root = source_dir.rstrip("/").encode()
    found = sorted({m.group(0).decode(errors="replace") for m in re.finditer(
        re.escape(root) + rb"/(?:apps|editor|engine|plugins|samples|tests|third_party|tools)/[ -~]*", data)})
    check(re.search(rb"\0tests/unit/[ -~]+\.cpp\0", data) is not None,
          f"U10: {binary.name} holds __FILE__ strings relative to the source tree (positive control)")
    check(not found, f"U10: {binary.name} holds no full source path {found[:3] or ''}")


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
    ap.add_argument("--unwinder-binary", default="", help="an executable that links ge_os's stack walk")
    ap.add_argument("--unwinder-lib", default="", help="libge_os.a, or libge_os.so in the shared build")
    ap.add_argument("--codegen-probe", required=True, help="ge_codegen_probe (tests/build/codegen_probe.cpp)")
    ap.add_argument("--fcontext-binary", action="append", default=[],
                    help="an executable or shared library that holds fcontext's jump (repeatable)")
    ap.add_argument("--source-dir", required=True, help="the source tree's root")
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

    if a.mimalloc_lib and base.read_bytes()[:8] == b"!<arch>\n":
        check_mimalloc_tls_readers(a, inlined_expected=bool(a.clang) and release)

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

    check_codegen_probe(a)

    if release:
        check_no_source_paths(binary, a.source_dir)
        if a.config == "Shipping" and a.unwinder_binary:
            check_no_source_paths(pathlib.Path(a.unwinder_binary), a.source_dir)

    for path in a.fcontext_binary:
        check_no_shadow_stack(a, pathlib.Path(path))

    if failures:
        print(f"{len(failures)} check(s) failed")
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
