#!/usr/bin/env python3
"""Run the engine's benchmarks and compare their results (F0.8, D16, D17).

Every program in tests/performance/ is built with ge_add_benchmark() and lists
itself in <build-dir>/benchmarks/<config>.json. This script runs them, gathers
their results into one JSON file and compares two such files.

  bench.py list                     the benchmarks of a build
  bench.py run [--out FILE]         timing run (default: all benchmarks)
  bench.py run --instructions       instruction counts under valgrind's callgrind
                                    (Linux; skips the nightly-only programs)
  bench.py run --smoke              each case a few times: does everything run?
  bench.py compare BASE CURRENT     a table of the changes; fails past --threshold

Measure in the Profile configuration (plan 2.1), the default. A timing run pins
each program to one performance core (the programs do it; --cpu N to choose)
and records which CPU and which kind of core it was: only compare timings from
one machine and one kind of core. Instruction counts are stable to about 1 %
on any machine (D17), so they are what a pull request is checked with; the
fiber programs and those that measure threads are nightly-only (timing).

In an instruction run, each program runs a short version of every counted case
(Session::time() and Session::count() in ge/bench/Bench.h) under callgrind,
which dumps the instructions of each case separately; the result is
instructions per operation. The program is copied to a temporary folder first:
valgrind 3.18 (Ubuntu 22.04) cannot read the separate .debug file next to it.

compare matches results by benchmark and name. A result counts as a regression
when it is worse than the baseline by more than --threshold percent (default:
2 for instruction counts, 5 for timings, plan 2.1's noise). --markdown prints
the table for a pull request description. Results past their plan budget are
marked; --fail-on-budget makes them fail too.

Exit codes: 0 fine, 1 a program failed or a result regressed, 2 usage or setup
error.

Standard library only, Python 3.10+ (D18).
"""

import argparse
import datetime
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DUMP_LABEL = re.compile(r"^desc: Trigger: Client Request: ge-bench\|(?P<name>.*)\|(?P<ops>\d+)$")
DUMP_TOTAL = re.compile(r"^(?:summary|totals):\s+(?P<ir>\d+)")


def fail(message, code=2):
    print(f"bench.py: {message}", file=sys.stderr)
    sys.exit(code)


def default_build_dir():
    preset = "windows-clang-cl" if os.name == "nt" else "linux-clang"
    return ROOT / "build" / preset


def load_manifest(build_dir, config):
    path = Path(build_dir) / "benchmarks" / f"{config}.json"
    if not path.is_file():
        fail(f"{path} not found: configure the build first (cmake --preset ...)")
    return json.loads(path.read_text(encoding="utf-8"))["benchmarks"]


def git_commit():
    try:
        out = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True)
        dirty = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"], cwd=ROOT,
                               capture_output=True, text=True, check=True).stdout.strip()
        return out.stdout.strip() + ("+dirty" if dirty else "")
    except (OSError, subprocess.CalledProcessError):
        # In CI's containers git refuses the checkout (another user owns it) unless a
        # step marked it safe; GitHub Actions names the commit in GITHUB_SHA anyway.
        return os.environ.get("GITHUB_SHA") or None


# --- run --------------------------------------------------------------------------------

def parse_dumps(folder):
    """Instructions per operation for each counted case in callgrind's dump files."""
    results = []
    for dump in sorted(folder.glob("callgrind.out.*")):
        name = ops = ir = None
        with dump.open(encoding="utf-8", errors="replace") as lines:
            for line in lines:
                if name is None and (m := DUMP_LABEL.match(line.rstrip("\n"))):
                    name, ops = m["name"], int(m["ops"])
                elif m := DUMP_TOTAL.match(line):
                    ir = int(m["ir"])
        if name is None or ir is None:
            continue   # the final dump at exit: nothing was collected outside a case
        part = int(dump.name.rsplit(".", 1)[-1]) if dump.name.count(".") >= 3 else 0
        results.append((part, {"name": name, "value": ir / ops if ops else 0.0, "unit": "instructions/op",
                               "budget": None, "better": "lower", "operations": ops, "instructions": ir}))
    return [r for _, r in sorted(results, key=lambda pair: pair[0])]


def run_program(bench, mode, cpu, timeout):
    """Runs one benchmark; returns (its JSON, ok)."""
    program = Path(bench["program"])
    if not program.is_file():
        print(f"  {bench['name']}: {program} is not built", file=sys.stderr)
        return None, False
    with tempfile.TemporaryDirectory(prefix="ge-bench-") as tmp:
        tmp = Path(tmp)
        out_json = tmp / "result.json"
        args = ["--json", str(out_json)]
        if mode == "smoke":
            args.append("--smoke")
        if cpu is not None:
            args += ["--cpu", str(cpu)]
        if mode == "instructions":
            copy = tmp / program.name
            shutil.copy2(program, copy)
            command = ["valgrind", "--tool=callgrind", "--collect-atstart=no",
                       f"--callgrind-out-file={tmp / 'callgrind.out.%p'}", str(copy), "--instructions", "--no-pin"]
            command += ["--json", str(out_json)]
        else:
            command = [str(program)] + args
        try:
            proc = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            print(f"  {bench['name']}: timed out after {timeout} s", file=sys.stderr)
            return None, False
        if proc.returncode != 0:
            print(f"  {bench['name']}: exit code {proc.returncode}\n{proc.stdout}{proc.stderr}", file=sys.stderr)
            return None, False
        if not out_json.is_file():
            print(f"  {bench['name']}: wrote no results", file=sys.stderr)
            return None, False
        data = json.loads(out_json.read_text(encoding="utf-8"))
        data["output"] = proc.stdout
        if mode == "instructions":
            data["results"] = parse_dumps(tmp)
        return data, True


def print_results(data):
    print(f"{data['benchmark']}: {data['title']}")
    env = data["environment"]
    where = f"CPU {env['pinned_cpu']} ({env['core_kind']} core)" if env.get("pinned_cpu") is not None else "not pinned"
    print(f"  {env['config']}, {env['compiler']}, {env['cpu']}, {where}")
    for r in data["results"]:
        budget = ""
        if r.get("budget"):
            over = r["value"] > r["budget"] if r["better"] == "lower" else r["value"] < r["budget"]
            budget = f"  budget {r['budget']:g}: {'OVER' if over else 'ok'}"
        error = f"  ±{r['error_percent']:.1f} %" if r.get("error_percent") is not None else ""
        print(f"  {r['name']:<28} {r['value']:>12.3f} {r['unit']}{error}{budget}")


def command_run(args):
    if args.instructions and args.smoke:
        fail("--instructions and --smoke exclude each other")
    mode = "instructions" if args.instructions else "smoke" if args.smoke else "timing"
    if mode == "instructions":
        if platform.system() != "Linux":
            fail("--instructions needs Linux (valgrind)")
        if shutil.which("valgrind") is None:
            fail("--instructions needs valgrind on PATH")

    benches = load_manifest(args.build_dir, args.config)
    if args.only:
        known = {b["name"] for b in benches}
        unknown = sorted(set(args.only) - known)
        if unknown:
            fail(f"no such benchmark: {', '.join(unknown)} (bench.py list)")
        benches = [b for b in benches if b["name"] in args.only]
    elif mode == "instructions" and not args.all:
        benches = [b for b in benches if not b["nightly_only"]]

    timeout = args.timeout or (1800 if mode == "timing" else 600)
    results = []
    ok = True
    for bench in benches:
        print(f"running {bench['name']} ({mode})", flush=True)
        data, good = run_program(bench, mode, args.cpu, timeout)
        ok &= good
        if data is not None:
            results.append(data)
            print_results(data)

    if args.out:
        combined = {
            "schema": 1,
            "mode": mode,
            "config": args.config,
            "commit": git_commit(),
            "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "host": platform.node(),
            "benchmarks": [{k: v for k, v in d.items() if k != "output"} for d in results],
        }
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out).write_text(json.dumps(combined, indent=2) + "\n", encoding="utf-8")
        print(f"results: {args.out}")
    return 0 if ok else 1


# --- compare ----------------------------------------------------------------------------

def flatten(data):
    table = {}
    for bench in data["benchmarks"]:
        for r in bench["results"]:
            table[(bench["benchmark"], r["name"], r["unit"])] = r
    return table


def command_compare(args):
    base = json.loads(Path(args.baseline).read_text(encoding="utf-8"))
    current = json.loads(Path(args.current).read_text(encoding="utf-8"))
    if base.get("mode") != current.get("mode"):
        fail(f"cannot compare runs of different kinds: {base.get('mode')} and {current.get('mode')}")
    threshold = args.threshold if args.threshold is not None else (2.0 if current["mode"] == "instructions" else 5.0)
    old, new = flatten(base), flatten(current)

    rows = []
    regressions = over_budget = 0
    for key in sorted(set(old) | set(new)):
        bench, name, unit = key
        a, b = old.get(key), new.get(key)
        if a is None or b is None:
            rows.append((bench, name, unit, a and a["value"], b and b["value"], None, "new" if a is None else "gone"))
            continue
        change = (b["value"] / a["value"] - 1.0) * 100.0 if a["value"] else 0.0
        worse = change if b["better"] == "lower" else -change
        verdict = ""
        if worse > threshold:
            verdict = "REGRESSION"
            regressions += 1
        elif worse < -threshold:
            verdict = "better"
        if b.get("budget"):
            over = b["value"] > b["budget"] if b["better"] == "lower" else b["value"] < b["budget"]
            if over:
                over_budget += 1
                verdict = (verdict + " " if verdict else "") + f"over budget {b['budget']:g}"
        rows.append((bench, name, unit, a["value"], b["value"], change, verdict))

    def number(value):
        return "-" if value is None else f"{value:.3f}"

    if args.markdown:
        print(f"Benchmarks ({current['mode']}, threshold {threshold:g} %): "
              f"{base.get('commit') or '?'} -> {current.get('commit') or '?'}\n")
        print("| Benchmark | Case | Unit | Before | After | Change | |")
        print("| --- | --- | --- | ---: | ---: | ---: | --- |")
        for bench, name, unit, a, b, change, verdict in rows:
            pct = "-" if change is None else f"{change:+.1f} %"
            print(f"| {bench} | {name} | {unit} | {number(a)} | {number(b)} | {pct} | {verdict} |")
    else:
        print(f"{current['mode']}, threshold {threshold:g} %")
        for bench, name, unit, a, b, change, verdict in rows:
            pct = "" if change is None else f"{change:+7.1f} %"
            print(f"  {bench:<14} {name:<28} {number(a):>12} -> {number(b):>12} {unit:<16} {pct:>9}  {verdict}")
    print(f"{regressions} regression(s), {over_budget} past their budget", file=sys.stderr)
    if regressions or (args.fail_on_budget and over_budget):
        return 1
    return 0


# --- list -------------------------------------------------------------------------------

def command_list(args):
    for bench in load_manifest(args.build_dir, args.config):
        built = "" if Path(bench["program"]).is_file() else "  (not built)"
        nightly = "  nightly only" if bench["nightly_only"] else ""
        print(f"{bench['name']:<16} {bench['program']}{nightly}{built}")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog=__doc__.split("\n\n", 1)[1])
    sub = parser.add_subparsers(dest="command", required=True)

    def build_options(p):
        p.add_argument("--build-dir", default=default_build_dir(), help="configured build (default: %(default)s)")
        p.add_argument("--config", default="Profile", help="configuration (default: %(default)s)")

    p = sub.add_parser("list", help="the benchmarks of a build")
    build_options(p)
    p.set_defaults(func=command_list)

    p = sub.add_parser("run", help="run benchmarks")
    build_options(p)
    p.add_argument("--only", nargs="+", metavar="NAME", help="these benchmarks (names from bench.py list)")
    p.add_argument("--instructions", action="store_true", help="count instructions under callgrind (Linux)")
    p.add_argument("--smoke", action="store_true", help="run each case a few times")
    p.add_argument("--all", action="store_true", help="with --instructions, the nightly-only programs too")
    p.add_argument("--cpu", type=int, help="pin to this CPU (default: the programs pick a performance core)")
    p.add_argument("--out", help="write the results here (JSON)")
    p.add_argument("--timeout", type=int, help="seconds per program")
    p.set_defaults(func=command_run)

    p = sub.add_parser("compare", help="compare two result files")
    p.add_argument("baseline")
    p.add_argument("current")
    p.add_argument("--threshold", type=float, help="percent (default: 2 for instructions, 5 for timings)")
    p.add_argument("--markdown", action="store_true", help="a table for a pull request")
    p.add_argument("--fail-on-budget", action="store_true", help="fail when a result is past its budget")
    p.set_defaults(func=command_compare)

    args = parser.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
