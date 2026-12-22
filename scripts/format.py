#!/usr/bin/env python3
"""Format and lint engine C and C++ code with the pinned LLVM tools (F0.6, D14).

clang-format and clang-tidy must be the exact LLVM version in
cmake/toolchain.json: their output changes between versions. The script finds
them (GE_CLANG_FORMAT / GE_CLANG_TIDY, the LLVM install folders, PATH) and
refuses any other version.

What it looks at:
  (default)       the lines changed since the base commit (--base, by default
                  the merge base with origin/main), including uncommitted
                  changes; new untracked files count as changed everywhere
  FILES...        these files, whole
  --all           every tracked C and C++ file, whole

Only changed lines are checked by default, so a change never has to reformat
code it did not touch. clang-tidy also skips lines whose only change is
whitespace: their code is the same, so a finding there was already there (a
reformat moves trailing comments). third_party/ is never formatted or linted.

What it does:
  (default)       reformats in place
  --check         changes nothing; prints the diff and fails if anything would
                  change, or if clang-tidy reports something (CI runs this)
  --tidy          also runs clang-tidy on the same files and lines
  --no-format     skips clang-format (with --tidy: lint only)

clang-tidy needs a compilation database from a configured (not necessarily
built) non-unity build: --build-dir (default build/linux-clang) and --config
(default Development) for a Ninja Multi-Config tree. A changed header is
checked through a translation unit in the database that includes it. Files the
database does not have (other OS) are skipped and listed. Files that must not
compile (tests/build/expect_fail_*) are never linted.

Exit codes: 0 clean, 1 findings, 2 usage or setup error.

Standard library only, Python 3.10+ (D18). Needs git on PATH.
"""

import argparse
import concurrent.futures
import difflib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLCHAIN = ROOT / "cmake" / "toolchain.json"

CXX_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inl", ".ipp"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".inl", ".ipp"}
NEVER_TOUCHED = ("third_party/",)               # vendored code, pinned by SHA-256 (D1)
NEVER_LINTED = (re.compile(r"^tests/build/expect_fail_"),)   # must not compile, by design

DIAGNOSTIC = re.compile(r"^(?P<file>.+?):(?P<line>\d+):(?P<col>\d+): (?P<kind>warning|error): (?P<text>.*)$")


class FormatError(Exception):
    pass


# --- tools ---------------------------------------------------------------------

def pinned_llvm_version():
    return json.loads(TOOLCHAIN.read_text(encoding="utf-8"))["llvm"]["version"]


def find_tool(name, env_var, version):
    """The first candidate whose --version reports the pinned version. If env_var
    is set, only that tool is tried."""
    major = version.split(".")[0]
    if os.environ.get(env_var):
        candidates = [os.environ[env_var]]
    else:
        candidates = [
            f"/usr/lib/llvm-{major}/bin/{name}",
            shutil.which(f"{name}-{major}"),
            shutil.which(name),
        ]
        if os.name == "nt":   # where CI installs LLVM, then the installer's default
            for folder in (r"C:\LLVM", str(Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "LLVM")):
                candidates.append(str(Path(folder) / "bin" / f"{name}.exe"))
    seen, wrong = set(), []
    for c in candidates:
        if not c or c in seen or not Path(c).is_file():
            continue
        seen.add(c)
        out = subprocess.run([c, "--version"], capture_output=True, text=True).stdout
        if re.search(rf"version {re.escape(version)}\b", out):
            return c
        wrong.append(f"{c}: {out.strip().splitlines()[0] if out.strip() else 'no version'}")
    detail = ("; found " + "; ".join(wrong)) if wrong else ""
    raise FormatError(f"{name} {version} (cmake/toolchain.json) not found{detail}. "
                      f"Install LLVM {version} or set {env_var}.")


# --- git and file selection -------------------------------------------------------

def git(*args):
    result = subprocess.run(["git", *args], cwd=ROOT, capture_output=True, text=True)
    if result.returncode != 0:
        raise FormatError(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout


def is_candidate(rel):
    return Path(rel).suffix in CXX_SUFFIXES and not rel.startswith(NEVER_TOUCHED)


def default_base():
    for ref in ("origin/main", "main"):
        try:
            return git("merge-base", "HEAD", ref).strip()
        except FormatError:
            continue
    raise FormatError("no origin/main or main to compare with; pass --base")


def changed_lines(base, ignore_space=False):
    """{relative path: [(first, last), ...]} of lines added or changed since base,
    working tree included. None as the value means the whole file. With
    ignore_space, lines whose only change is whitespace do not count."""
    space = ["-w"] if ignore_space else []
    diff = git("diff", "-U0", *space, "--no-color", "--no-ext-diff", "--diff-filter=d", base, "--")
    result, current = {}, None
    for line in diff.splitlines():
        if line.startswith("+++ "):
            path = line[4:]
            current = path[2:] if path.startswith("b/") else None
            if current is not None and not is_candidate(current):
                current = None
        elif line.startswith("@@") and current is not None:
            m = re.match(r"@@ -\S+ \+(\d+)(?:,(\d+))? @@", line)
            first, count = int(m.group(1)), int(m.group(2) or "1")
            if count > 0:
                result.setdefault(current, []).append((first, first + count - 1))
    for rel in git("ls-files", "--others", "--exclude-standard").splitlines():
        if is_candidate(rel):
            result[rel] = None
    return result


def select_files(args, ignore_space=False):
    if args.files:
        out = {}
        for f in args.files:
            rel = Path(f).resolve().relative_to(ROOT).as_posix()
            if not is_candidate(rel):
                print(f"skipped (not engine C/C++): {rel}")
                continue
            out[rel] = None
        return out
    if args.all:
        return {rel: None for rel in git("ls-files").splitlines() if is_candidate(rel)}
    return changed_lines(args.base or default_base(), ignore_space)


# --- clang-format -------------------------------------------------------------------

def format_one(clang_format, rel, ranges):
    path = ROOT / rel
    cmd = [clang_format, "--style=file"]
    for first, last in ranges or []:
        cmd.append(f"--lines={first}:{last}")
    cmd.append(str(path))
    result = subprocess.run(cmd, cwd=ROOT, capture_output=True)
    if result.returncode != 0:
        return rel, None, result.stderr.decode("utf-8", "replace")
    return rel, result.stdout, None


def run_format(clang_format, files, check, jobs, scope):
    failed = False
    changed = []
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(lambda item: format_one(clang_format, *item), sorted(files.items())))
    for rel, formatted, error in results:
        if error is not None:
            print(f"clang-format failed on {rel}:\n{error}", file=sys.stderr)
            failed = True
            continue
        original = (ROOT / rel).read_bytes()
        if formatted == original:
            continue
        changed.append(rel)
        if check:
            before = original.decode("utf-8", "replace").splitlines(keepends=True)
            after = formatted.decode("utf-8", "replace").splitlines(keepends=True)
            sys.stdout.writelines(difflib.unified_diff(before, after, f"a/{rel}", f"b/{rel}"))
        else:
            (ROOT / rel).write_bytes(formatted)
    if changed:
        verb = "needs formatting" if check else "reformatted"
        for rel in changed:
            print(f"{verb}: {rel}")
        if check:
            command = f"python3 scripts/format.py {scope}" if scope else "python3 scripts/format.py"
            print(f"Run: {command}   (reformats in place)")
            failed = True
    return failed


# --- clang-tidy ---------------------------------------------------------------------

def load_database(build_dir, config):
    """Entries of the compilation database for one configuration, one per file,
    written to <build_dir>/ge-tidy/ for clang-tidy -p."""
    db_path = build_dir / "compile_commands.json"
    if not db_path.is_file():
        raise FormatError(f"{db_path} not found: configure that build first (cmake --preset ...)")
    entries = json.loads(db_path.read_text(encoding="utf-8"))
    marker = f"/{config}/"
    picked = [e for e in entries if marker in e.get("output", "").replace("\\", "/")]
    if not picked:
        picked = entries   # a single-configuration build
    by_file = {}
    for e in picked:
        file = Path(e["directory"], e["file"]).resolve()
        by_file.setdefault(file, e)
    if any(re.search(r"unity_\d+_cxx\.cxx$", str(f)) for f in by_file):
        raise FormatError(f"{db_path} comes from a unity build: its entries are unity files, not the sources. "
                          "Configure with -DGE_UNITY_BUILD=OFF.")
    out_dir = build_dir / "ge-tidy"
    out_dir.mkdir(exist_ok=True)
    (out_dir / "compile_commands.json").write_text(json.dumps(list(by_file.values()), indent=1), encoding="utf-8")
    return out_dir, by_file


INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)


def includers(by_file):
    """Translation units in the database by the names they include."""
    index = {}
    for tu in sorted(by_file):
        try:
            text = tu.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for name in INCLUDE.findall(text):
            index.setdefault(name, []).append(tu)
    return index


def header_include_key(rel):
    """How code names a header: the part after the last include/ folder, else the file name."""
    parts = Path(rel).parts
    if "include" in parts:
        i = len(parts) - 1 - parts[::-1].index("include")
        return "/".join(parts[i + 1:])
    return parts[-1]


def tidy_plan(files, by_file, whole_tree):
    """[(translation unit, line filter or None)] and the files that were skipped."""
    if whole_tree:
        # Tracked files only: the database also lists generated sources in the build tree.
        tus = [(ROOT / rel).resolve() for rel in files if not any(p.match(rel) for p in NEVER_LINTED)]
        return [(tu, None) for tu in tus if tu in by_file], []
    index = includers(by_file)
    per_tu, skipped = {}, []
    for rel, ranges in sorted(files.items()):
        if any(p.match(rel) for p in NEVER_LINTED):
            continue
        path = (ROOT / rel).resolve()
        if path in by_file:
            tu = path
        elif path.suffix in HEADER_SUFFIXES:
            key = header_include_key(rel)
            users = [tu for name, tus in index.items() if name == key or name.endswith("/" + key) for tu in tus]
            if not users:
                skipped.append(f"{rel} (no translation unit in the database includes it)")
                continue
            tu = sorted(users)[0]
        else:
            skipped.append(f"{rel} (not in the compilation database: built only on another OS, "
                           "or added after the last configure)")
            continue
        entry = {"name": str(path)}
        if ranges:
            entry["lines"] = [[a, b] for a, b in ranges]
        per_tu.setdefault(tu, []).append(entry)
    return [(tu, filters) for tu, filters in per_tu.items()], skipped


def tidy_one(clang_tidy, db_dir, tu, filters):
    cmd = [clang_tidy, "-p", str(db_dir), "--quiet"]
    if filters is not None:
        cmd.append("--line-filter=" + json.dumps(filters))
    cmd.append(str(tu))
    result = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, errors="replace")
    return result.stdout + result.stderr


def parse_diagnostics(output):
    """Diagnostic blocks (the warning line plus its notes and source excerpt), keyed by their first line."""
    blocks, current = {}, None
    for line in output.splitlines():
        m = DIAGNOSTIC.match(line)
        if m:
            current = line
            blocks.setdefault(current, [])
        elif re.match(r"^\d+ (warnings?|errors?) generated\.$", line) or line.startswith("Suppressed "):
            current = None
        elif current is not None:
            blocks[current].append(line)
    return blocks


def run_tidy(clang_tidy, args, files):
    db_dir, by_file = load_database(Path(args.build_dir).resolve(), args.config)
    plan, skipped = tidy_plan(files, by_file, args.all and not args.files)
    for s in skipped:
        print(f"clang-tidy skipped: {s}")
    if not plan:
        print("clang-tidy: nothing to check")
        return False
    print(f"clang-tidy: {len(plan)} translation unit(s), {args.config} database in {args.build_dir}")
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        outputs = list(pool.map(lambda p: tidy_one(clang_tidy, db_dir, *p), plan))
    findings = {}
    for out in outputs:
        for first, rest in parse_diagnostics(out).items():
            findings.setdefault(first, rest)
    def short(line):
        return line.replace(str(ROOT) + os.sep, "").replace(str(ROOT) + "/", "")

    for first in sorted(findings, key=short):
        print(short(first))
        for line in findings[first]:
            print(short(line))
    print(f"clang-tidy: {len(findings)} finding(s)")
    return bool(findings)


# --- main -----------------------------------------------------------------------------

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=__doc__.split("\n\n", 1)[1])
    parser.add_argument("files", nargs="*", help="files to process whole (default: the changed lines)")
    parser.add_argument("--all", action="store_true", help="every tracked C and C++ file, whole")
    parser.add_argument("--base", help="commit to compare with (default: merge base with origin/main)")
    parser.add_argument("--check", action="store_true", help="change nothing; fail on any difference or finding")
    parser.add_argument("--tidy", action="store_true", help="also run clang-tidy")
    parser.add_argument("--no-format", action="store_true", help="skip clang-format")
    parser.add_argument("--build-dir", default=str(ROOT / "build" / "linux-clang"),
                        help="configured non-unity build with compile_commands.json (default: build/linux-clang)")
    parser.add_argument("--config", default="Development", help="configuration whose commands clang-tidy uses")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = parser.parse_args(argv)
    if args.files and (args.all or args.base):
        parser.error("give files, or --all, or --base, not several")
    if args.no_format and not args.tidy:
        parser.error("--no-format without --tidy does nothing")

    try:
        version = pinned_llvm_version()
        files = select_files(args)
        if not files:
            print("no changed C or C++ files")
            return 0
        failed = False
        if not args.no_format:
            clang_format = find_tool("clang-format", "GE_CLANG_FORMAT", version)
            scope = " ".join(args.files) if args.files else "--all" if args.all else \
                f"--base {args.base}" if args.base else ""
            failed |= run_format(clang_format, files, args.check, args.jobs, scope)
        if args.tidy:
            clang_tidy = find_tool("clang-tidy", "GE_CLANG_TIDY", version)
            tidy_files = select_files(args, ignore_space=True)
            if tidy_files:
                failed |= run_tidy(clang_tidy, args, tidy_files)
            else:
                print("clang-tidy: only whitespace changed, nothing to check")
        return 1 if failed else 0
    except FormatError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
