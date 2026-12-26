#!/usr/bin/env python3
"""Fetch, verify and pin the engine's third-party dependencies (decision D1).

Every dependency is pinned in third_party/deps.lock (JSON):
  - "vendored" entries are committed under third_party/<name>/ and pinned by a
    SHA-256 per file;
  - "fetched" entries are downloaded by this script into third_party/_src/<name>/
    (git-ignored) at an exact commit and pinned by a SHA-256 over the extracted
    file tree (R19: never over a GitHub /archive/ tarball, whose bytes may change).

A fetched entry may list "patch_files" (unified diffs under third_party/, applied in
order with git apply after the upstream tree is verified). Its "tree_sha256"
stays the hash of the upstream tree, so a pin still proves what was downloaded;
"patched_tree_sha256" is the hash of the tree after the patches, which is what
lands in third_party/_src/<name>/ and what verify and the stamp check.

Nothing reaches the network at configure time: CMake only checks the stamp this
script writes after verifying a fetch (third_party/cmake/GEDeps.cmake).

Commands:
  fetch    [names]   download missing or outdated fetched dependencies and verify them
  verify   [names]   re-hash everything on disk against deps.lock (CI runs this)
  pin NAME --repo URL --ref REF ...
                     resolve REF to a commit, fetch it and write its lock entry
                     (adding a dependency or upgrading one)
  notices  [--check] write third_party/THIRD_PARTY_NOTICES.txt from the lock

Files are written straight from git's object store (ls-tree + cat-file), never
through a checkout, so line endings are byte-identical on every OS and the tree
hash matches everywhere. Symlinks are skipped (they do not reproduce on Windows);
submodules are an error. The hash covers paths and contents only (Windows has no
execute bits); the execute bit is still restored on POSIX.

Standard library only, Python 3.10+ (D18). Needs git on PATH.
"""

import argparse
import hashlib
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
THIRD_PARTY = ROOT / "third_party"
LOCK = THIRD_PARTY / "deps.lock"
SRC = THIRD_PARTY / "_src"
NOTICES = THIRD_PARTY / "THIRD_PARTY_NOTICES.txt"
STAMP = ".ge-dep.json"


class DepsError(Exception):
    pass


# --- lock file -----------------------------------------------------------------

def load_lock():
    return json.loads(LOCK.read_text(encoding="utf-8"))


def save_lock(lock):
    LOCK.write_text(json.dumps(lock, indent=2) + "\n", encoding="utf-8")


def select(lock, names, kind=None):
    deps = lock["dependencies"]
    known = {d["name"] for d in deps}
    unknown = [n for n in names if n not in known]
    if unknown:
        raise DepsError(f"unknown dependencies: {', '.join(unknown)} (known: {', '.join(sorted(known))})")
    return [d for d in deps if (not names or d["name"] in names) and (kind is None or d["kind"] == kind)]


# --- hashing -------------------------------------------------------------------

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def tree_hash(directory):
    """SHA-256 over 'path NUL sha256(content) LF' for every file, sorted by path."""
    directory = Path(directory)
    entries = []
    for p in directory.rglob("*"):
        if p.is_file() and p.name != STAMP:
            entries.append((p.relative_to(directory).as_posix(), sha256_file(p)))
    h = hashlib.sha256()
    for rel, digest in sorted(entries):
        h.update(rel.encode("utf-8") + b"\0" + digest.encode("ascii") + b"\n")
    return h.hexdigest(), len(entries)


# --- git -----------------------------------------------------------------------

def git(args, cwd=None, input_bytes=None):
    result = subprocess.run(["git", *args], cwd=cwd, input=input_bytes,
                            capture_output=True, check=False)
    if result.returncode != 0:
        raise DepsError(f"git {' '.join(args)} failed:\n{result.stderr.decode(errors='replace')}")
    return result.stdout


def resolve_ref(repo, ref):
    """Commit a tag or branch points to (peeled for annotated tags)."""
    out = git(["ls-remote", repo, f"refs/tags/{ref}^{{}}", f"refs/tags/{ref}", f"refs/heads/{ref}"]).decode()
    lines = [l.split("\t") for l in out.splitlines() if l]
    peeled = [sha for sha, name in lines if name.endswith("^{}")]
    if peeled:
        return peeled[0]
    if lines:
        return lines[0][0]
    if len(ref) == 40 and all(c in "0123456789abcdef" for c in ref):
        return ref
    raise DepsError(f"{repo}: no tag or branch named '{ref}'")


def materialize(repo, commit, dest):
    """Write the tree of `commit` into `dest` from git's object store."""
    with tempfile.TemporaryDirectory(prefix="ge-deps-") as tmp:
        git(["init", "--bare", "-q", tmp])
        git(["fetch", "--depth", "1", "--no-tags", "-q", repo, commit], cwd=tmp)
        head = git(["rev-parse", "FETCH_HEAD"], cwd=tmp).decode().strip()
        if head != commit:
            raise DepsError(f"{repo}: fetched {head}, expected {commit}")
        listing = git(["ls-tree", "-r", "-z", "--full-tree", "FETCH_HEAD"], cwd=tmp)
        blobs, symlinks, unsupported = [], [], []
        for entry in listing.split(b"\0"):
            if not entry:
                continue
            meta, path = entry.split(b"\t", 1)
            mode, kind, sha = meta.decode().split()
            path = path.decode("utf-8")
            if kind == "blob" and mode in ("100644", "100755"):
                blobs.append((path, mode, sha))
            elif mode == "120000":
                symlinks.append(path)
            else:
                unsupported.append(f"{path} ({kind})")
        if unsupported:
            # A submodule would silently leave out code; fail loudly instead.
            raise DepsError(f"{repo}@{commit[:12]}: unsupported tree entries: " + ", ".join(unsupported[:10]))
        # Symlinks do not reproduce on Windows. They are skipped on every OS, so
        # the tree hash stays the same everywhere; the libraries' build files
        # never need them (zstd has two, in its command-line tests).
        for path in symlinks:
            print(f"    skipped symlink {path}")
        data = git(["cat-file", "--batch"], cwd=tmp,
                   input_bytes=b"".join(sha.encode() + b"\n" for _, _, sha in blobs))
    pos = 0
    for path, mode, sha in blobs:
        header_end = data.index(b"\n", pos)
        header = data[pos:header_end].split()
        if header[0].decode() != sha or header[1] != b"blob":
            raise DepsError(f"cat-file returned {header!r} for {path}")
        size = int(header[2])
        content = data[header_end + 1:header_end + 1 + size]
        pos = header_end + 1 + size + 1
        target = dest / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)
        if mode == "100755" and os.name == "posix":
            target.chmod(target.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)


# --- commands ------------------------------------------------------------------

def stamp_matches(dep):
    stamp_file = SRC / dep["name"] / STAMP
    if not stamp_file.is_file():
        return False
    stamp = json.loads(stamp_file.read_text(encoding="utf-8"))
    return (stamp.get("commit") == dep["commit"] and stamp.get("tree_sha256") == dep["tree_sha256"]
            and stamp.get("patched_tree_sha256", "") == dep.get("patched_tree_sha256", ""))


def apply_patches(dep, directory):
    """Apply the entry's patches, in order, to the tree in `directory`."""
    for rel in dep.get("patch_files", []):
        patch = THIRD_PARTY / rel
        if not patch.is_file():
            raise DepsError(f"{dep['name']}: patch {rel} not found under third_party/")
        # An empty git directory of its own and an explicit work tree: patch paths
        # are relative to `directory`, never to the engine's repository around it.
        # No line-ending conversion from the user's config (Windows runners default
        # to core.autocrlf=true): the patched tree must hash the same on every OS.
        with tempfile.TemporaryDirectory(prefix="ge-deps-patch-") as tmp:
            git(["init", "--bare", "-q", tmp])
            try:
                git(["-c", "core.autocrlf=false", "-c", "core.eol=lf", "--git-dir", tmp, "--work-tree", ".",
                     "apply", "--whitespace=nowarn", str(patch)], cwd=directory)
            except DepsError as e:
                raise DepsError(f"{dep['name']}: patch {rel} does not apply to {dep['version']}: {e}") from None
        print(f"    applied {rel}")


def fetch_one(dep, force=False):
    name = dep["name"]
    if not force and stamp_matches(dep):
        print(f"  {name}: up to date ({dep['version']})")
        return
    print(f"  {name}: fetching {dep['version']} ({dep['commit'][:12]}) from {dep['repo']}")
    SRC.mkdir(parents=True, exist_ok=True)
    staging = SRC / f".{name}.partial"
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir()
    materialize(dep["repo"], dep["commit"], staging)
    digest, count = tree_hash(staging)
    if dep.get("tree_sha256") and digest != dep["tree_sha256"]:
        shutil.rmtree(staging)
        raise DepsError(f"{name}: tree hash {digest} does not match deps.lock {dep['tree_sha256']}")
    stamp = {"name": name, "commit": dep["commit"], "tree_sha256": digest}
    patched = ""
    if dep.get("patch_files"):
        try:
            apply_patches(dep, staging)
        except DepsError:
            shutil.rmtree(staging)
            raise
        patched, count = tree_hash(staging)
        if dep.get("patched_tree_sha256") and patched != dep["patched_tree_sha256"]:
            shutil.rmtree(staging)
            raise DepsError(f"{name}: patched tree hash {patched} does not match deps.lock "
                            f"{dep['patched_tree_sha256']} (a patch changed: pin again)")
        stamp["patched_tree_sha256"] = patched
    (staging / STAMP).write_text(json.dumps(stamp, indent=2) + "\n", encoding="utf-8")
    final = SRC / name
    if final.exists():
        shutil.rmtree(final)
    staging.rename(final)
    shown = patched or digest
    print(f"  {name}: {count} files, tree {shown[:16]}... verified{' (patched)' if patched else ''}")
    return digest, patched


def cmd_fetch(args):
    lock = load_lock()
    for dep in select(lock, args.names, "fetched"):
        fetch_one(dep, args.force)
    return 0


def cmd_verify(args):
    lock = load_lock()
    bad = 0
    for dep in select(lock, args.names):
        name = dep["name"]
        if dep["kind"] == "vendored":
            before = bad
            for rel, want in dep["files"].items():
                path = THIRD_PARTY / name / rel
                got = sha256_file(path) if path.is_file() else "missing"
                if got != want:
                    print(f"  FAIL {name}/{rel}: {got}")
                    bad += 1
            extra = sorted(p.relative_to(THIRD_PARTY / name).as_posix()
                           for p in (THIRD_PARTY / name).rglob("*") if p.is_file()
                           and p.relative_to(THIRD_PARTY / name).as_posix() not in dep["files"])
            for rel in extra:
                print(f"  FAIL {name}/{rel}: not in deps.lock")
                bad += 1
            if bad == before:
                print(f"  ok   {name} ({len(dep['files'])} vendored files)")
        else:
            directory = SRC / name
            if not directory.is_dir():
                print(f"  FAIL {name}: not fetched (run: python3 scripts/deps.py fetch)")
                bad += 1
                continue
            digest, count = tree_hash(directory)
            want = dep.get("patched_tree_sha256") or dep["tree_sha256"]
            if digest != want:
                print(f"  FAIL {name}: tree {digest} != deps.lock {want}")
                bad += 1
            else:
                patches = len(dep.get("patch_files", []))
                print(f"  ok   {name} ({count} files{f', {patches} patch(es)' if patches else ''})")
    print("all dependencies verified" if not bad else f"{bad} problem(s)")
    return 1 if bad else 0


def cmd_pin(args):
    lock = load_lock()
    commit = resolve_ref(args.repo, args.ref)
    deps = lock["dependencies"]
    entry = next((d for d in deps if d["name"] == args.name), None)
    if entry is None:
        entry = {"name": args.name, "kind": "fetched"}
        deps.append(entry)
    elif entry["kind"] != "fetched":
        raise DepsError(f"{args.name} is vendored; pin manages fetched dependencies only")
    entry.update({"version": args.ref, "repo": args.repo, "commit": commit, "tree_sha256": ""})
    if entry.get("patch_files"):
        entry["patched_tree_sha256"] = ""
    for key in ("spdx", "owner_module", "used_for"):
        if getattr(args, key):
            entry[key] = getattr(args, key)
    if args.license_file:
        entry["license_files"] = args.license_file
    for key in ("spdx", "owner_module", "used_for", "license_files"):
        if key not in entry:
            raise DepsError(f"{args.name}: --{key.replace('_', '-')} is required for a new dependency")
    entry["tree_sha256"], patched = fetch_one(entry, force=True)
    if patched:
        entry["patched_tree_sha256"] = patched
    for rel in entry["license_files"]:
        if not (SRC / args.name / rel).is_file():
            raise DepsError(f"{args.name}: license file {rel} not found in the fetched tree")
    save_lock(lock)
    print(f"pinned {args.name} {args.ref} -> {commit}")
    return 0


def license_path(dep, rel):
    base = THIRD_PARTY / dep["name"] if dep["kind"] == "vendored" else SRC / dep["name"]
    return base / rel


def render_notices(lock):
    out = ["Third-party software notices",
           "Generated by scripts/deps.py from third_party/deps.lock. Do not edit.", ""]
    for dep in sorted(lock["dependencies"], key=lambda d: d["name"]):
        out += ["=" * 78, f"{dep['name']} {dep['version']} ({dep['spdx']})",
                f"{dep['repo']} @ {dep['commit']}"]
        out += [f"Modified by the engine: third_party/{rel}" for rel in dep.get("patch_files", [])]
        out += ["=" * 78, ""]
        for rel in dep["license_files"]:
            path = license_path(dep, rel)
            if not path.is_file():
                raise DepsError(f"{dep['name']}: license file {path} missing (fetch first)")
            out += [path.read_text(encoding="utf-8", errors="replace").rstrip(), ""]
    return "\n".join(out) + "\n"


def cmd_notices(args):
    text = render_notices(load_lock())
    if args.check:
        current = NOTICES.read_text(encoding="utf-8") if NOTICES.is_file() else ""
        if current != text:
            print(f"{NOTICES.relative_to(ROOT)} is out of date: run python3 scripts/deps.py notices")
            return 1
        print(f"{NOTICES.relative_to(ROOT)} is up to date")
        return 0
    NOTICES.write_text(text, encoding="utf-8", newline="\n")
    print(f"wrote {NOTICES.relative_to(ROOT)}")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=__doc__.split("\n\n", 1)[1])
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("fetch", help="download missing or outdated fetched dependencies")
    p.add_argument("names", nargs="*")
    p.add_argument("--force", action="store_true", help="re-download even if up to date")
    p.set_defaults(func=cmd_fetch)

    p = sub.add_parser("verify", help="re-hash all dependencies on disk against deps.lock")
    p.add_argument("names", nargs="*")
    p.set_defaults(func=cmd_verify)

    p = sub.add_parser("pin", help="add or upgrade a fetched dependency")
    p.add_argument("name")
    p.add_argument("--repo", required=True, help="git URL")
    p.add_argument("--ref", required=True, help="tag, branch or commit")
    p.add_argument("--spdx", help="SPDX license identifier")
    p.add_argument("--owner-module", help="the one engine module that links it (D1)")
    p.add_argument("--used-for", help="why the engine needs it")
    p.add_argument("--license-file", action="append", help="license file path inside the tree (repeatable)")
    p.set_defaults(func=cmd_pin)

    p = sub.add_parser("notices", help="write THIRD_PARTY_NOTICES.txt")
    p.add_argument("--check", action="store_true", help="fail if the file is out of date")
    p.set_defaults(func=cmd_notices)

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except DepsError as e:
        print(f"deps.py: error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
