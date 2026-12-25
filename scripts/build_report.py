#!/usr/bin/env python3
"""Build-time report and the header budget check (F0.10, D25, plan 2.2).

  build_report.py report [--build-dir DIR] [--config C]
        Reads the -ftime-trace files of a build configured with GE_TIME_TRACE=ON
        and lists the slowest files, the most expensive headers and the costliest
        template instantiations of the engine's code and tests (--all: with the
        dependencies). --markdown for a pull request, --json FILE.
  build_report.py headers [--build-dir DIR] [--config C] [--check]
        Front-end cost of including each public base header on its own, against
        plan 2.2's budget (50 ms). --check fails when one is over.

report: the traces are the <object>.json files Clang and clang-cl write next to
each object file. A file's time is Clang's own ExecuteCompiler, split into the
front end (preprocessing, parsing, templates) and the back end (code generation).
A header's time is its "Source" span: inclusive, with everything it includes, and
"self" without the headers it includes. Clang records only spans of at least
0.5 ms (-ftime-trace-granularity), so cheap headers do not appear and include
counts are lower bounds. A header that many files include adds up even if each
inclusion is cheap: that is where a precompiled header or a lighter include
helps.

headers: each header is compiled alone (a file with one #include line) with the
flags of one of base's own source files, taken from compile_commands.json, a few
times with -ftime-trace; the cost is the fastest "Total Frontend" minus that of an
empty file, which is the work of the compiler's start-up and the command-line
macros. The compiles run pinned to one performance core on Linux (--cpu to
choose, --cpu -1 for none): unpinned on a hybrid CPU they wander by several ms.
Measured with the configuration's flags; the budget is for Development, the
default. Works on a clang-cl build folder too (the xwin cross build runs clang-cl
on Linux).

Exit codes: 0 fine, 1 a header over its budget (with --check), 2 usage or setup
error.

Standard library only, Python 3.10+ (D18).
"""

import argparse
import collections
import json
import os
import platform
import shlex
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER_BUDGET_MS = 50.0  # plan 2.2: front-end cost of any single public base header
BASE_INCLUDE = ROOT / "engine" / "core" / "base" / "include"


def fail(message):
    print(f"build_report.py: {message}", file=sys.stderr)
    sys.exit(2)


def default_build_dir():
    preset = "windows-clang-cl" if platform.system() == "Windows" else "linux-clang"
    return ROOT / "build" / preset


def shown(path):
    """A path relative to the repository when it is inside it."""
    path = os.path.normpath(path)
    try:
        return Path(path).resolve().relative_to(ROOT).as_posix()
    except (ValueError, OSError):
        return path


# --- report ------------------------------------------------------------------------

def find_traces(build_dir, config):
    """Clang's trace files of one configuration: CMakeFiles/<target>.dir/<config>/..."""
    marker = os.sep + config + os.sep
    traces = []
    for path in build_dir.rglob("*.json"):
        text = str(path)
        if "CMakeFiles" in text and marker in text and path.name != "compile_commands.json":
            traces.append(path)
    return sorted(traces)


def trace_unit(path):
    """(target, source) from <dir>/CMakeFiles/<target>.dir/<config>/<source>.json."""
    parts = path.parts
    for i in range(len(parts) - 1, -1, -1):
        if parts[i].endswith(".dir") and i > 0 and parts[i - 1] == "CMakeFiles":
            target = parts[i][: -len(".dir")]
            source = "/".join(parts[i + 2:])[: -len(".json")]
            return target, source
    return "?", path.name


def read_trace(path):
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or "traceEvents" not in data:
        return None
    return data["traceEvents"]


def header_spans(events):
    """[(start, end, path)] of the "Source" spans; Clang writes them as b/e pairs."""
    spans = []
    open_spans = []
    for event in events:
        if event.get("name") != "Source":
            continue
        if event.get("ph") == "b":
            open_spans.append((event["ts"], event.get("args", {}).get("detail", "?")))
        elif event.get("ph") == "e" and open_spans:
            start, path = open_spans.pop()
            spans.append((start, event["ts"], path))
    return spans


def self_times(spans):
    """{span index: time without the spans nested in it}."""
    order = sorted(range(len(spans)), key=lambda i: (spans[i][0], -spans[i][1]))
    own = {i: spans[i][1] - spans[i][0] for i in order}
    stack = []
    for i in order:
        start, end, _ = spans[i]
        while stack and spans[stack[-1]][1] <= start:
            stack.pop()
        if stack and end <= spans[stack[-1]][1]:
            own[stack[-1]] -= end - start
        stack.append(i)
    return own


def summarize(build_dir, config, everything):
    traces = find_traces(build_dir, config)
    if not everything:
        # The build folder mirrors the source tree: third_party/ is the dependencies,
        # built once and cached; the rest is the engine's own code and its tests.
        traces = [t for t in traces if t.relative_to(build_dir).parts[0] != "third_party"]
    if not traces:
        fail(f"no -ftime-trace files for {config} in {build_dir}: configure with -DGE_TIME_TRACE=ON and build")
    files = []
    headers = collections.defaultdict(lambda: {"inclusive_us": 0, "self_us": 0, "count": 0})
    templates = collections.defaultdict(lambda: {"us": 0, "count": 0})
    for path in traces:
        events = read_trace(path)
        if events is None:
            continue
        totals = {}
        for event in events:
            name = event.get("name")
            if event.get("ph") == "X" and name in ("ExecuteCompiler", "Total Frontend", "Total Backend"):
                totals[name] = totals.get(name, 0) + event.get("dur", 0)
            elif event.get("ph") == "X" and name in ("InstantiateClass", "InstantiateFunction"):
                entry = templates[event.get("args", {}).get("detail", "?")]
                entry["us"] += event.get("dur", 0)
                entry["count"] += 1
        target, source = trace_unit(path)
        files.append({
            "target": target,
            "source": source,
            "total_ms": totals.get("ExecuteCompiler", 0) / 1000,
            "frontend_ms": totals.get("Total Frontend", 0) / 1000,
            "backend_ms": totals.get("Total Backend", 0) / 1000,
        })
        spans = header_spans(events)
        own = self_times(spans)
        for i, (start, end, header) in enumerate(spans):
            entry = headers[shown(header)]
            entry["inclusive_us"] += end - start
            entry["self_us"] += own[i]
            entry["count"] += 1
    return files, headers, templates


def cmd_report(args):
    build_dir = Path(args.build_dir).resolve()
    files, headers, templates = summarize(build_dir, args.config, args.all)
    files.sort(key=lambda f: f["total_ms"], reverse=True)
    total_s = sum(f["total_ms"] for f in files) / 1000
    header_rows = sorted(headers.items(), key=lambda kv: kv[1]["inclusive_us"], reverse=True)
    template_rows = sorted(templates.items(), key=lambda kv: kv[1]["us"], reverse=True)
    top = args.top

    if args.json:
        Path(args.json).write_text(json.dumps({
            "schema": 1,
            "config": args.config,
            "files": files,
            "compile_seconds": total_s,
            "headers": [{"header": h, "inclusive_ms": v["inclusive_us"] / 1000, "self_ms": v["self_us"] / 1000,
                         "count": v["count"]} for h, v in header_rows],
            "templates": [{"name": n, "ms": v["us"] / 1000, "count": v["count"]} for n, v in template_rows[:200]],
        }, indent=2) + "\n", encoding="utf-8")

    def short(text, width):
        return text if len(text) <= width else "…" + text[-(width - 1):]

    if args.markdown:
        scope = "everything" if args.all else "engine code and tests"
        print(f"### Build time ({args.config}, {scope}): {len(files)} files, {total_s:.1f} s of compiling\n")
        print("| File | Target | Total ms | Front end | Back end |")
        print("| --- | --- | ---: | ---: | ---: |")
        for f in files[:top]:
            print(f"| `{f['source']}` | {f['target']} | {f['total_ms']:.0f} | {f['frontend_ms']:.0f} "
                  f"| {f['backend_ms']:.0f} |")
        print("\n| Header | Included (≥ 0.5 ms) | Inclusive ms | Self ms |")
        print("| --- | ---: | ---: | ---: |")
        for header, v in header_rows[:top]:
            print(f"| `{header}` | {v['count']} | {v['inclusive_us'] / 1000:.0f} | {v['self_us'] / 1000:.0f} |")
        print("\n| Template instantiation | Count | ms |")
        print("| --- | ---: | ---: |")
        for name, v in template_rows[:top]:
            print(f"| `{short(name, 90)}` | {v['count']} | {v['us'] / 1000:.0f} |")
        return 0

    scope = "engine code, tests and dependencies" if args.all else "engine code and tests (--all: dependencies too)"
    print(f"{args.config}, {scope}: {len(files)} files, {total_s:.1f} s of compiling, one after another")
    print(f"\nslowest files                                                     total  front   back ms")
    for f in files[:top]:
        print(f"  {short(f['target'] + ': ' + f['source'], 62):<62} {f['total_ms']:6.0f} {f['frontend_ms']:6.0f} "
              f"{f['backend_ms']:6.0f}")
    print(f"\nmost expensive headers (spans of 0.5 ms or more)         included  inclusive   self ms")
    for header, v in header_rows[:top]:
        print(f"  {short(header, 58):<58} {v['count']:6} {v['inclusive_us'] / 1000:9.0f} {v['self_us'] / 1000:8.0f}")
    print(f"\ncostliest template instantiations                                 count      ms")
    for name, v in template_rows[:top]:
        print(f"  {short(name, 62):<62} {v['count']:6} {v['us'] / 1000:7.0f}")
    return 0


# --- headers -----------------------------------------------------------------------

def performance_cpu():
    """A performance core's first logical CPU, not on CPU 0's core (Linux), or None."""
    sysfs = Path("/sys/devices/system/cpu")

    def cpus(text):
        result = []
        for part in text.strip().split(","):
            if "-" in part:
                low, high = part.split("-")
                result.extend(range(int(low), int(high) + 1))
            elif part:
                result.append(int(part))
        return result

    def read(path):
        try:
            return path.read_text(encoding="ascii")
        except OSError:
            return None

    usable = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []
    if not usable:
        return None
    hybrid = read(Path("/sys/devices/cpu_core/cpus"))  # Intel hybrid CPUs: the performance cores
    candidates = [c for c in (cpus(hybrid) if hybrid else usable) if c in usable]
    core0 = read(sysfs / "cpu0" / "topology" / "core_id")
    for cpu in candidates:
        siblings = read(sysfs / f"cpu{cpu}" / "topology" / "thread_siblings_list")
        core = read(sysfs / f"cpu{cpu}" / "topology" / "core_id")
        if siblings is None or core is None:
            continue
        if cpus(siblings)[0] == cpu and (core0 is None or core.strip() != core0.strip()):
            return cpu
    return candidates[0] if candidates else None


def base_compile_command(build_dir, config):
    """The compile command of one of base's own .cpp files in this configuration."""
    database = build_dir / "compile_commands.json"
    if not database.exists():
        fail(f"{database} not found: configure the build first (cmake --preset ...)")
    entries = json.loads(database.read_text(encoding="utf-8"))
    base_src = (ROOT / "engine" / "core" / "base" / "src").as_posix()
    for entry in entries:
        command = entry.get("command") or " ".join(entry.get("arguments", []))
        if Path(entry["file"]).as_posix().startswith(base_src) and f"/{config}/" in command.replace("\\", "/"):
            return entry, shlex.split(command)
    fail(f"no compile command of engine/core/base/src for {config} in {database}")
    return None


def front_end_argv(argv, source):
    """argv without its output, source, dependency file and LTO flags."""
    clang_cl = "clang-cl" in Path(argv[0]).name.lower() or any(a.startswith("/nologo") for a in argv)
    out = []
    skip = 0
    for arg in argv:
        if skip:
            skip -= 1
            continue
        if arg in ("-o", "-MT", "-MF"):
            skip = 1
            continue
        if arg in ("-c", "--", "-MD", source) or arg.startswith(("-flto", "/Fo", "-Fo")):
            continue
        if Path(arg).as_posix() == Path(source).as_posix():
            continue
        out.append(arg)
    return out, clang_cl


def front_end_ms(argv, clang_cl, directory, source, work, repeat):
    """The fastest of `repeat` front-end times of compiling `source`, in ms."""
    obj = work / "unit.obj"
    trace = work / "unit.json"
    if clang_cl:
        command = argv + ["/clang:-ftime-trace", f"/Fo{obj}", "-c", "--", str(source)]
    else:
        command = argv + ["-ftime-trace", "-c", str(source), "-o", str(obj)]
    best = None
    for _ in range(repeat):
        trace.unlink(missing_ok=True)
        done = subprocess.run(command, cwd=directory, capture_output=True, text=True)
        if done.returncode != 0:
            fail(f"compiling {source} failed:\n{done.stdout}{done.stderr}")
        events = read_trace(trace)
        if events is None:
            fail(f"no trace from compiling {source} ({trace}): is this Clang?")
        ms = sum(e.get("dur", 0) for e in events if e.get("name") == "Total Frontend") / 1000
        best = ms if best is None else min(best, ms)
    return best


def cmd_headers(args):
    build_dir = Path(args.build_dir).resolve()
    entry, argv = base_compile_command(build_dir, args.config)
    if "clang" not in Path(argv[0]).name.lower():
        fail(f"{argv[0]} is not Clang: the header check needs -ftime-trace (a Clang or clang-cl build folder)")
    argv, clang_cl = front_end_argv(argv, entry["file"])

    root = Path(args.include_root).resolve()
    headers = args.header or sorted(p.relative_to(root).as_posix() for p in root.rglob("*.h"))
    if not headers:
        fail(f"no headers under {root}")

    cpu = performance_cpu() if args.cpu is None else (None if args.cpu < 0 else args.cpu)
    pinned = "not pinned"
    if cpu is not None and hasattr(os, "sched_setaffinity"):
        os.sched_setaffinity(0, {cpu})  # the compilers inherit it
        pinned = f"pinned to CPU {cpu}"

    rows = []
    with tempfile.TemporaryDirectory(prefix="ge-headers-") as tmp:
        work = Path(tmp)
        empty = work / "empty.cpp"
        empty.write_text("\n", encoding="utf-8")
        baseline = front_end_ms(argv, clang_cl, entry["directory"], empty, work, args.repeat)
        print(f"{args.config}, {Path(argv[0]).name}, {pinned}, best of {args.repeat}; "
              f"an empty file: {baseline:.1f} ms (subtracted)")
        unit = work / "unit.cpp"
        for header in headers:
            unit.write_text(f'#include "{header}"\n', encoding="utf-8")
            cost = front_end_ms(argv, clang_cl, entry["directory"], unit, work, args.repeat) - baseline
            rows.append({"header": header, "ms": cost, "budget_ms": args.budget})
            mark = "  OVER" if cost > args.budget else ""
            print(f"  {header:<36} {cost:6.1f} ms{mark}", flush=True)

    over = [r for r in rows if r["ms"] > args.budget]
    print(f"{len(rows)} headers, budget {args.budget:g} ms: "
          + (f"{len(over)} over ({', '.join(r['header'] for r in over)})" if over else "all within"))
    if args.markdown:
        print(f"\n### Header front-end cost ({args.config}, {Path(argv[0]).name}, budget {args.budget:g} ms)\n")
        print("| Header | ms | |")
        print("| --- | ---: | --- |")
        for r in sorted(rows, key=lambda r: r["ms"], reverse=True):
            print(f"| `{r['header']}` | {r['ms']:.1f} | {'over' if r['ms'] > args.budget else ''} |")
    if args.json:
        Path(args.json).write_text(json.dumps({
            "schema": 1, "config": args.config, "compiler": Path(argv[0]).name, "cpu": cpu,
            "repeat": args.repeat, "empty_ms": baseline, "headers": rows,
        }, indent=2) + "\n", encoding="utf-8")
    return 1 if args.check and over else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog="\n".join(__doc__.splitlines()[2:]))
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("report", help="slowest files, headers and templates of a traced build")
    p.add_argument("--build-dir", default=str(default_build_dir()))
    p.add_argument("--config", default="Development")
    p.add_argument("--top", type=int, default=15, help="rows per table (default 15)")
    p.add_argument("--all", action="store_true", help="the dependencies (third_party/) too, not only engine code and tests")
    p.add_argument("--markdown", action="store_true", help="markdown tables, for a pull request")
    p.add_argument("--json", metavar="FILE", help="also write everything as JSON")
    p.set_defaults(func=cmd_report)

    p = sub.add_parser("headers", help="front-end cost of each public base header (plan 2.2)")
    p.add_argument("--build-dir", default=str(default_build_dir()))
    p.add_argument("--config", default="Development")
    p.add_argument("--repeat", type=int, default=7, help="compiles per header; the fastest counts (default 7)")
    p.add_argument("--budget", type=float, default=HEADER_BUDGET_MS, help="ms per header (default: plan 2.2's 50)")
    p.add_argument("--cpu", type=int, help="pin to this CPU (default: a performance core; -1: no pinning)")
    p.add_argument("--include-root", default=str(BASE_INCLUDE), help="where the headers are (default: base's)")
    p.add_argument("--header", action="append", help="only this header, relative to the root (repeatable)")
    p.add_argument("--check", action="store_true", help="exit 1 when a header is over its budget")
    p.add_argument("--markdown", action="store_true", help="also print a markdown table")
    p.add_argument("--json", metavar="FILE", help="also write the results as JSON")
    p.set_defaults(func=cmd_headers)

    args = parser.parse_args()
    if getattr(args, "repeat", 1) < 1:
        fail("--repeat must be at least 1")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
