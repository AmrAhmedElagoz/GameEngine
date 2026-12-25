#!/usr/bin/env python3
"""Scaffold an engine module (F0.9; plan section 1, the layer rule).

Creates, for module NAME in LAYER:
  <folder>/CMakeLists.txt          ge_add_module(NAME LAYER <layer> DEPS ...)
  <folder>/include/ge/NAME/        public headers ("ge/NAME/..."), empty
  <folder>/src/                    private sources, empty
  <folder>/README.md               scope
  <folder>/KT.md                   from docs/templates/KT.md
  tests/unit/NAME/                 unit tests: each *.cpp is picked up, no CMake edit
  tests/performance/NAME/          benchmarks: register each in tests/performance/CMakeLists.txt
and adds add_subdirectory() for the folder at the end of its layer's block, or
after its last dependency's if that comes later (a platform module that uses
jobs), so CMake sees every dependency first. <folder> is engine/<layer>/NAME, or
tools/NAME for the tools layer.

The module has no sources yet, so CMake makes it an INTERFACE target until the
first .cpp lands in src/. Dependencies are checked like ge_add_module checks them:
each must exist, and be in the same layer, a lower one, or the core layer.
--dry-run prints what would be written. Exit 0 on success, 1 on a bad name,
layer or dependency, 2 on a setup error. Standard library only, Python 3.10+ (D18).
"""

import argparse
import datetime
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LAYERS = ["platform", "core", "resources", "systems", "gameplay", "tools"]  # cmake/GEModule.cmake
NAME = re.compile(r"^[a-z][a-z0-9_]*$")
ADD_MODULE = re.compile(r"ge_add_module\(\s*(\w+)\s+LAYER\s+(\w+)", re.S)


class ScaffoldError(Exception):
    pass


def existing_modules(root):
    """{name: (layer, folder)} from every ge_add_module() call in the tree."""
    modules = {}
    for top in ("engine", "tools", "editor", "plugins", "apps"):
        for cmake in sorted((root / top).rglob("CMakeLists.txt")) if (root / top).is_dir() else ():
            for m in ADD_MODULE.finditer(cmake.read_text(encoding="utf-8")):
                modules[m.group(1)] = (m.group(2), cmake.parent)
    return modules


def check_request(name, layer, deps, modules):
    if not NAME.match(name):
        raise ScaffoldError(f"'{name}': a module name is lower_snake_case (it becomes ge::{name}, GE_{name.upper()}_API)")
    if name in modules:
        raise ScaffoldError(f"module '{name}' exists already, in {modules[name][1]}")
    rank = LAYERS.index(layer)
    for dep in deps:
        if dep not in modules:
            raise ScaffoldError(f"dependency '{dep}' is not a module (known: {', '.join(sorted(modules))})")
        dep_layer = modules[dep][0]
        if LAYERS.index(dep_layer) > rank and dep_layer != "core":
            raise ScaffoldError(f"layer violation: '{name}' ({layer}) cannot depend on '{dep}' ({dep_layer}); "
                                "a layer may only call the layers beneath it, and the core layer")


def module_folder(root, layer, name):
    return root / "tools" / name if layer == "tools" else root / "engine" / layer / name


def subdirectory_file(root, layer):
    """The CMakeLists.txt that adds the layer's modules, and the folder its paths start from."""
    return (root / "tools" / "CMakeLists.txt", root / "tools") if layer == "tools" else \
           (root / "engine" / "CMakeLists.txt", root / "engine")


def add_subdirectory_line(text, layer, entry, dep_entries):
    """text with add_subdirectory(entry) added after the layer's last
    add_subdirectory (paths starting with "<layer>/"; the file's last one for the
    tools layer), or after the last dependency's, whichever comes later: CMake
    must see every dependency first. A line inside if() ... endif() moves past
    the endif()."""
    lines = text.splitlines(keepends=True)
    calls = [(i, m.group(1)) for i, l in enumerate(lines)
             for m in [re.match(r"\s*add_subdirectory\(\s*([^\s)]+)", l)] if m]
    if layer == "tools":
        candidates = [i for i, _ in calls]
    else:
        candidates = [i for i, path in calls if path.startswith(layer + "/")]
        if not candidates:
            raise ScaffoldError(f"no add_subdirectory({layer}/...) block found to extend")
    candidates += [i for i, path in calls if path in dep_entries]
    last = max(candidates, default=len(lines) - 1)
    depth = sum(1 for l in lines[:last + 1] if re.match(r"\s*if\(", l)) - \
        sum(1 for l in lines[:last + 1] if re.match(r"\s*endif\(", l))
    while depth > 0 and last + 1 < len(lines):
        last += 1
        if re.match(r"\s*endif\(", lines[last]):
            depth -= 1
    if lines and not lines[last].endswith("\n"):
        lines[last] += "\n"
    lines.insert(last + 1, f"add_subdirectory({entry})\n")
    return "".join(lines)


def title_of(name):
    return name.replace("_", " ").capitalize()


def render(root, name, layer, deps, title, author, folder):
    rel = folder.relative_to(root).as_posix()
    up = "/".join([".."] * len(Path(rel).parts))
    deps_cmake = f"\n    DEPS {' '.join(deps)}" if deps else ""
    deps_text = ", ".join(deps) if deps else "none"
    deps_kt = ", ".join(f"`{d}`" for d in deps) if deps else "none"
    files = {}
    files["CMakeLists.txt"] = f"ge_add_module({name}\n    LAYER {layer}{deps_cmake})\n"
    files["README.md"] = (
        f"# {title} (`ge::{name}`)\n\n"
        f"**Layer:** {layer} · **Depends on:** {deps_text}\n\n"
        "- _What this module does, in a few bullets._\n"
        "- _What it does not do, if that is easy to get wrong._\n\n"
        "See `docs/plan.md` for the full design.\n")
    template = (root / "docs" / "templates" / "KT.md").read_text(encoding="utf-8")
    kt = (template
          .replace("<Module title>", title)
          .replace("`ge::<name>`", f"`ge::{name}`")
          .replace("`<path>/`", f"`{rel}/`")
          .replace("| <layer> |", f"| {layer} |")
          .replace("| <modules> |", f"| {deps_kt} |")
          .replace("(<relative path>/docs/plan.md#<section>)", f"({up}/docs/plan.md)"))
    if author:
        today = datetime.date.today().isoformat()
        entry = (f"### {today} — Module created ({author})\n"
                 f"- **What changed:** Scaffolded with `scripts/new_module.py`: `ge_add_module({name} LAYER {layer})`"
                 f"{', depends on ' + deps_text if deps else ''}; empty `include/ge/{name}/` and `src/`; "
                 f"`tests/unit/{name}/` and `tests/performance/{name}/`.\n"
                 "- **Why:**\n- **Impact on other modules:** none yet (an INTERFACE target until `src/` has a source).\n"
                 "- **Follow-ups:**\n")
        kt = kt.replace("<!-- Entry template:", entry + "\n<!-- Entry template:")
    files["KT.md"] = kt
    for leftover in re.findall(r"<(?:Module title|name|path|layer|modules|relative path|section)>", kt):
        raise ScaffoldError(f"docs/templates/KT.md changed: {leftover} was not filled in; update new_module.py")
    return files


def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Scaffold an engine module: folder, CMakeLists.txt with ge_add_module, KT.md from "
                    "docs/templates/KT.md, README.md, test and benchmark folders.",
        epilog="Example: new_module.py vfs_cache --layer resources --deps base vfs --author Jane")
    ap.add_argument("name", help="module name, lower_snake_case (target ge::NAME)")
    ap.add_argument("--layer", required=True, choices=LAYERS)
    ap.add_argument("--deps", nargs="*", default=[], help="engine modules it uses (public dependencies)")
    ap.add_argument("--title", help="human title for README.md and KT.md (default: from the name)")
    ap.add_argument("--author", help="adds a first KT.md log entry signed with this name")
    ap.add_argument("--root", type=Path, default=ROOT, help="repository root (default: this script's)")
    ap.add_argument("--dry-run", action="store_true", help="print what would be written, write nothing")
    a = ap.parse_args(argv)
    root = a.root.resolve()
    try:
        if not (root / "cmake" / "GEModule.cmake").is_file():
            print(f"error: {root} is not the engine repository", file=sys.stderr)
            return 2
        modules = existing_modules(root)
        check_request(a.name, a.layer, a.deps, modules)
        folder = module_folder(root, a.layer, a.name)
        if folder.exists():
            raise ScaffoldError(f"{folder.relative_to(root)} exists already")
        files = render(root, a.name, a.layer, a.deps, a.title or title_of(a.name), a.author, folder)
        cmake_file, cmake_base = subdirectory_file(root, a.layer)
        entry = folder.relative_to(cmake_base).as_posix()
        dep_entries = {modules[d][1].relative_to(cmake_base).as_posix() for d in a.deps
                       if modules[d][1].is_relative_to(cmake_base)}
        new_cmake = add_subdirectory_line(cmake_file.read_text(encoding="utf-8"), a.layer, entry, dep_entries)
    except ScaffoldError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    keep = [folder / "include" / "ge" / a.name / ".gitkeep", folder / "src" / ".gitkeep",
            root / "tests" / "unit" / a.name / ".gitkeep", root / "tests" / "performance" / a.name / ".gitkeep"]
    keep = [k for k in keep if not k.parent.exists()]
    writes = [(folder / n, t) for n, t in files.items()] + [(k, "") for k in keep]
    for path, _ in writes:
        print(f"{'would create' if a.dry_run else 'create'} {path.relative_to(root).as_posix()}")
    print(f"{'would add' if a.dry_run else 'add'} add_subdirectory({entry}) to {cmake_file.relative_to(root).as_posix()}")
    if a.dry_run:
        return 0
    for path, text in writes:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8", newline="\n")
    cmake_file.write_text(new_cmake, encoding="utf-8", newline="\n")
    print(f"\nNext: put headers in {folder.relative_to(root).as_posix()}/include/ge/{a.name}/ and sources in src/, "
          f"fill in README.md and KT.md, and reconfigure.")
    if not a.author:
        print("KT.md has no log entry yet: add one (or pass --author next time).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
