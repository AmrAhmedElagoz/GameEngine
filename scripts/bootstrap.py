#!/usr/bin/env python3
"""Set up a fresh checkout for building (F0.9; D1, D2, D18, D22).

  1. checks the toolchain against cmake/toolchain.json: Python, git, CMake, Ninja,
     the compiler the preset names (Clang at the pinned version; GCC 12 or later;
     MSVC from a developer prompt), and for Clang presets the matching linker.
     clang-format and clang-tidy (format.py), sccache, Intel SDE and valgrind are
     reported, not required
  2. runs scripts/deps.py fetch and verify (D1)
  3. fetches Git LFS files, once the repository has any (PGO profiles, D22)
  4. configures the preset: linux-clang on Linux, windows-clang-cl on Windows

Stops before step 2 if a required tool is missing or at the wrong version.
--check runs step 1 only. Arguments after "--" go to cmake. Exit 0 on success,
1 on a toolchain or step failure. Standard library only, Python 3.10+ (D18).
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLCHAIN = ROOT / "cmake" / "toolchain.json"
PRESETS = ROOT / "CMakePresets.json"
TOOLS_CACHE = Path.home() / ".cache" / "ge-tools"   # where local tools are unpacked (cmake/KT.md)
WINDOWS = os.name == "nt"


def version_tuple(text):
    return tuple(int(p) for p in re.findall(r"\d+", text)[:3])


def output(cmd):
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, errors="replace", check=False)
    except OSError:
        return ""
    return (result.stdout + result.stderr).strip()


class Report:
    def __init__(self):
        self.failed = 0

    def line(self, status, name, detail):
        print(f"  {status:<4} {name:<14} {detail}")
        if status == "FAIL":
            self.failed += 1


# --- presets -------------------------------------------------------------------------

def preset_cache_variables(name):
    """The cacheVariables of a configure preset, inherited ones included."""
    presets = {p["name"]: p for p in json.loads(PRESETS.read_text(encoding="utf-8"))["configurePresets"]}
    if name not in presets:
        visible = sorted(n for n, p in presets.items() if not p.get("hidden"))
        raise SystemExit(f"error: no configure preset '{name}' (presets: {', '.join(visible)})")
    variables = {}

    def collect(preset_name):
        preset = presets[preset_name]
        inherits = preset.get("inherits", [])
        for parent in [inherits] if isinstance(inherits, str) else inherits:
            collect(parent)
        variables.update(preset.get("cacheVariables", {}))

    collect(name)
    return variables


# --- the toolchain check ----------------------------------------------------------------

def check_clang(report, tool, pinned, label):
    """A Clang tool from PATH, which is what CMake and the presets use."""
    found = shutil.which(tool)
    text = output([found, "--version"]) if found else ""
    got = re.search(r"(?:version|LLD) (\d+\.\d+\.\d+)", text)
    if not found:
        hint = ""
        major = pinned.split(".")[0]
        for candidate in ([Path(f"/usr/lib/llvm-{major}/bin/{tool}")] if not WINDOWS else
                          [Path(r"C:\LLVM\bin") / f"{tool}.exe",
                           Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "LLVM" / "bin" / f"{tool}.exe"]):
            if candidate.is_file():
                hint = f" ({candidate} exists: put its folder on PATH)"
        report.line("FAIL", label, f"{tool} not on PATH; LLVM {pinned} needed{hint}")
        return False
    if not got or got.group(1) != pinned:
        report.line("FAIL", label, f"{found} is {got.group(1) if got else 'unknown'}, toolchain.json pins {pinned}")
        return False
    report.line("ok", label, f"{found} {pinned}")
    return True


def check_toolchain(preset):
    pins = json.loads(TOOLCHAIN.read_text(encoding="utf-8"))
    llvm = pins["llvm"]["version"]
    variables = preset_cache_variables(preset)
    report = Report()
    print(f"Toolchain (cmake/toolchain.json; preset {preset}):")

    python_min = version_tuple(pins["python_minimum"])
    here = sys.version_info[:3]
    report.line("ok" if here >= python_min else "FAIL", "Python",
                f"{'.'.join(map(str, here))} (needs {pins['python_minimum']}+)")

    git = shutil.which("git")
    report.line("ok" if git else "FAIL", "git", output([git, "--version"]) if git else "not found (deps.py needs it)")

    cmake = shutil.which("cmake")
    if cmake:
        got = re.search(r"version (\d+\.\d+\.\d+)", output([cmake, "--version"]))
        got_text = got.group(1) if got else "unknown"
        ok = got is not None and version_tuple(got_text) >= version_tuple(pins["cmake_minimum"])
        note = "" if got_text == pins["cmake_ci"] else f"; CI uses {pins['cmake_ci']}"
        report.line("ok" if ok else "FAIL", "CMake", f"{got_text} (needs {pins['cmake_minimum']}+{note})")
    else:
        report.line("FAIL", "CMake", f"not found (needs {pins['cmake_minimum']}+)")

    ninja = shutil.which("ninja")
    report.line("ok" if ninja else "FAIL", "Ninja",
                output([ninja, "--version"]) if ninja else "not found (the presets use Ninja Multi-Config)")

    compiler = Path(variables.get("CMAKE_CXX_COMPILER", "")).name.lower().removesuffix(".exe")
    if compiler.startswith("clang"):
        check_clang(report, compiler, llvm, "compiler")
        if compiler == "clang-cl":
            check_clang(report, "lld-link", llvm, "linker")
            # llvm-lib reports no version: it must come from the same LLVM as clang-cl.
            lib, cl = shutil.which("llvm-lib"), shutil.which("clang-cl")
            same = lib and cl and Path(lib).parent == Path(cl).parent
            report.line("ok" if same else "FAIL", "archiver",
                        f"{lib}" if same else f"llvm-lib {'at ' + lib if lib else 'not on PATH'}: "
                                              f"needs the one next to clang-cl (LLVM {llvm})")
        else:
            check_clang(report, "ld.lld", llvm, "linker")
    elif compiler in ("g++", "gcc") or compiler.startswith("g++-"):
        found = shutil.which(compiler)
        got = output([found, "-dumpfullversion"]) if found else ""
        minimum = pins["compatibility_compilers"]["gcc_minimum"]
        ok = bool(got) and version_tuple(got) >= version_tuple(minimum)
        report.line("ok" if ok else "FAIL", "compiler", f"{found or compiler} {got or 'not found'} (needs {minimum}+)")
    elif compiler == "cl":
        found = shutil.which("cl")
        report.line("ok" if found else "FAIL", "compiler",
                    found or f"cl not on PATH: open a developer prompt (VS {pins['compatibility_compilers']['msvc_minimum']}+)")
    else:
        report.line("WARN", "compiler", f"preset names '{compiler or '?'}': not checked")

    if WINDOWS and compiler in ("clang-cl", "cl"):
        # The Windows presets take the SDK and libraries from the developer environment.
        dev = os.environ.get("VSCMD_VER") or os.environ.get("INCLUDE")
        report.line("ok" if dev else "FAIL", "VS env",
                    f"developer environment {os.environ.get('VSCMD_VER', 'set')}" if dev else
                    "not set: run from a x64 Native Tools prompt (or vcvars64.bat)")

    if not WINDOWS and compiler.startswith("clang"):
        selected = re.search(r"Selected GCC installation: (\S+)",
                             output([shutil.which(compiler) or compiler, "-v", "-x", "c++", os.devnull, "-fsyntax-only"]))
        gcc = Path(selected.group(1)).name if selected else "none"
        wanted = pins["compatibility_compilers"]["gcc_minimum"]
        report.line("ok" if gcc == wanted else "WARN", "libstdc++",
                    f"Clang uses GCC {gcc}'s" + ("" if gcc == wanted else f"; CI uses GCC {wanted}'s (D2)"))

    print("Reported, not required:")
    for tool in ("clang-format", "clang-tidy"):
        found = shutil.which(tool)
        got = re.search(r"version (\d+\.\d+\.\d+)", output([found, "--version"])) if found else None
        ok = got is not None and got.group(1) == llvm
        report.line("ok" if ok else "WARN", tool,
                    f"{found} {got.group(1)}" if ok else
                    f"{found or 'not found'}{' ' + got.group(1) if got else ''}: scripts/format.py needs {llvm}")

    sccache_pin = pins["sccache"]["version"]
    sccache_dir = os.environ.get("GE_SCCACHE_DIR") or str(TOOLS_CACHE / f"sccache-{sccache_pin}")
    sccache = shutil.which("sccache", path=sccache_dir) or shutil.which("sccache")
    got = re.search(r"(\d+\.\d+\.\d+)", output([sccache, "--version"])) if sccache else None
    if got and got.group(1) == sccache_pin:
        report.line("ok", "sccache", f"{sccache} {sccache_pin}")
    else:
        found = f"{sccache} {got.group(1) if got else ''}".strip() if sccache else "not found"
        report.line("WARN", "sccache", f"{found}: {sccache_pin} for -DGE_SCCACHE=ON (D25)")

    sde_pin = pins["intel_sde"]["version"]
    sde_dir = os.environ.get("GE_SDE_DIR") or str(TOOLS_CACHE / f"sde-{sde_pin}")
    sde = shutil.which("sde64", path=sde_dir) or shutil.which("sde64")
    report.line("ok" if sde else "WARN", "Intel SDE",
                sde or f"not found: the D10 CPU-check tests are skipped (unpack {sde_pin} to {sde_dir} or set GE_SDE_DIR)")

    if not WINDOWS:
        valgrind = shutil.which("valgrind")
        report.line("ok" if valgrind else "WARN", "valgrind",
                    output([valgrind, "--version"]) if valgrind else "not found: bench.py --instructions needs it")
    return report.failed == 0


# --- the steps ----------------------------------------------------------------------------

def step(title, cmd):
    print(f"\n== {title}: {' '.join(str(c) for c in cmd)}")
    sys.stdout.flush()
    return subprocess.run(cmd, cwd=ROOT, check=False).returncode == 0


def has_lfs_files():
    attributes = ROOT / ".gitattributes"
    return attributes.is_file() and "filter=lfs" in attributes.read_text(encoding="utf-8")


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    cmake_args = args[args.index("--") + 1:] if "--" in args else []
    args = args[:args.index("--")] if "--" in args else args
    ap = argparse.ArgumentParser(
        description="Check the toolchain against cmake/toolchain.json, fetch the pinned dependencies, "
                    "fetch Git LFS files and configure the default preset.",
        epilog="Arguments after -- go to cmake, e.g. bootstrap.py -- -DGE_SCCACHE=ON")
    ap.add_argument("--preset", default="windows-clang-cl" if WINDOWS else "linux-clang",
                    help="configure preset (default: %(default)s)")
    ap.add_argument("--check", action="store_true", help="check the toolchain only")
    ap.add_argument("--no-deps", action="store_true", help="skip deps.py fetch and verify")
    ap.add_argument("--no-configure", action="store_true", help="skip the CMake configure step")
    a = ap.parse_args(args)

    if not check_toolchain(a.preset):
        print("\nToolchain check failed: fix the FAIL lines above (cmake/KT.md has the setup).")
        return 1
    if a.check:
        print("\nToolchain ok.")
        return 0

    python = sys.executable
    if not a.no_deps:
        if not step("dependencies", [python, ROOT / "scripts" / "deps.py", "fetch"]):
            return 1
        if not step("dependencies", [python, ROOT / "scripts" / "deps.py", "verify"]):
            return 1

    if has_lfs_files():
        if not shutil.which("git-lfs"):
            print("\nerror: the repository has Git LFS files: install git-lfs", file=sys.stderr)
            return 1
        if not step("Git LFS", ["git", "lfs", "pull"]):
            return 1
    else:
        print("\n== Git LFS: no LFS files yet (they arrive with the PGO profiles, D22)")

    if not a.no_configure:
        if not step("configure", ["cmake", "--preset", a.preset, *cmake_args]):
            return 1
        print(f"\nDone. Build with: cmake --build build/{a.preset} --config Development")
    return 0


if __name__ == "__main__":
    sys.exit(main())
