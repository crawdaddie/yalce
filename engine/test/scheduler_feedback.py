#!/usr/bin/env python3
"""Feedback loop: run scheduler correctness suite and profile benchmark.

Builds the engine, runs test_scheduler_invariants, then measures scheduler
workloads and compares medians to a saved baseline.
"""
import argparse
import json
import shutil
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ENGINE = ROOT / "engine"
BUILD = ENGINE / "build"
DEFAULT_BASELINE = ENGINE / "test" / "scheduler_baseline.json"
WORKLOADS = ("scheduler128", "events64", "lookup256", "lookup4096")


def run(cmd, **kwargs):
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True, **kwargs)


def build_engine_and_tests():
    result = run(["make", "-C", "engine", "--no-print-directory"])
    if result.returncode != 0:
        print(result.stdout + result.stderr, file=sys.stderr)
        raise SystemExit("engine build failed")

    test_bin = BUILD / "test_scheduler_invariants"
    result = run(
        [
            "cc",
            "-g",
            "-Iengine",
            "-Ilang",
            "-o",
            str(test_bin),
            "engine/test/test_scheduler_invariants.c",
            "-lm",
            "-lpthread",
        ]
    )
    if result.returncode != 0:
        print(result.stdout + result.stderr, file=sys.stderr)
        raise SystemExit("test build failed")

    bench_bin = BUILD / "bench_scheduler"
    result = run(
        [
            "cc",
            "-O3",
            "-g",
            "-Iengine",
            "-o",
            str(bench_bin),
            "engine/test/bench_scheduler.c",
            "-L" + str(BUILD),
            "-lyalce_synth",
            "-Wl,-rpath," + str(BUILD),
            "-Wl,--allow-shlib-undefined",
            "-lm",
            "-lpthread",
        ]
    )
    if result.returncode != 0:
        print(result.stdout + result.stderr, file=sys.stderr)
        raise SystemExit("benchmark build failed")

    return test_bin, bench_bin


def run_tests(test_bin):
    result = subprocess.run([str(test_bin)], cwd=ROOT, text=True, capture_output=True)
    if result.returncode != 0:
        print(result.stdout)
        print(result.stderr, file=sys.stderr)
        raise SystemExit("scheduler invariant tests failed")
    summary = [line for line in result.stdout.splitlines() if "tests passed" in line]
    print(summary[-1] if summary else "scheduler invariant tests passed")


def run_benchmark(bench_bin, repeats, cpu):
    prefix = []
    if cpu is not None and shutil.which("taskset"):
        prefix = ["taskset", "-c", str(cpu)]

    rows = {}
    for workload in WORKLOADS:
        values = []
        for _ in range(repeats):
            result = subprocess.run(
                [*prefix, str(bench_bin), workload],
                cwd=ROOT,
                text=True,
                capture_output=True,
                timeout=60,
            )
            if result.returncode != 0:
                print(result.stdout + result.stderr, file=sys.stderr)
                raise SystemExit(f"benchmark failed: {workload}")
            values.append(json.loads(result.stdout)["ns_per_op"])
        rows[workload] = {
            "median": statistics.median(values),
            "min": min(values),
            "max": max(values),
        }
    return rows


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--cpu", type=int, default=2)
    parser.add_argument("--baseline", type=Path, default=DEFAULT_BASELINE)
    parser.add_argument("--save-baseline", action="store_true")
    parser.add_argument("--no-tests", action="store_true")
    args = parser.parse_args()

    test_bin, bench_bin = build_engine_and_tests()
    if not args.no_tests:
        run_tests(test_bin)

    rows = run_benchmark(bench_bin, args.repeats, args.cpu)

    baseline = None
    if args.baseline.exists() and not args.save_baseline:
        baseline = json.loads(args.baseline.read_text())

    print(f"{'workload':<14} {'ns/op':>10} {'min':>10} {'max':>10} {'vs baseline':>12}")
    for workload in WORKLOADS:
        row = rows[workload]
        delta = ""
        if baseline and workload in baseline:
            base = baseline[workload]
            delta = f"{100.0 * (row['median'] - base) / base:+.1f}%"
        print(
            f"{workload:<14} {row['median']:>10.2f} "
            f"{row['min']:>10.2f} {row['max']:>10.2f} {delta:>12}"
        )

    if args.save_baseline:
        args.baseline.parent.mkdir(parents=True, exist_ok=True)
        args.baseline.write_text(
            json.dumps({w: rows[w]["median"] for w in WORKLOADS}, indent=2) + "\n"
        )
        print(f"Saved baseline to {args.baseline}")


if __name__ == "__main__":
    main()
