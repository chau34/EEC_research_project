#!/usr/bin/env python3
"""Run:
    python3 evaluation.py --seeds 0,1,2
    python3 evaluation.py --inputs all --seeds 0,1,2,3,4
    python3 evaluation.py --inputs CPUBound-1,IOHeavy-1 --seeds 0

Produces runs.csv (each simulation) and summary.csv (per workload and mode),
plus a small console comparison against 8 cores / 10 ms.

Credit to ChatGPT for guiding the process of creating this script
"""

import argparse
import csv
import math
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

CONFIGS = [
    ("baseline", 10, 8),
    ("quantum_5ms", 5, 8),
    ("quantum_20ms", 20, 8),
    ("cores_4", 10, 4),
    ("cores_16", 10, 16),
]

MODE_NAMES = {
    0: "preemptive",
    1: "cooperative",
    2: "hybrid",
    3: "improved_preemptive"
}

DEFAULT_INPUTS = "CPUBound-1,Interactive-1,IOHeavy-1,LightLoad-1,LongHog-1,ManyTiny-1,Mixed-1,Surge-1"
METRICS = ["energy_j", "avg_turnaround_us", "avg_slowdown", "context_switches"]
RUN_FIELDS = ["config", "quantum_ms", "cores", "input", "mode", "seed",
              "status", "energy_j", "avg_turnaround_us", "avg_slowdown",
              "context_switches", "end_time_us", "processes", "completed", "error"]
SUMMARY_FIELDS = ["config", "quantum_ms", "cores", "input", "mode", "n_ok",
                  "median_energy_j", "median_turnaround_us", "median_slowdown",
                  "median_context_switches", "median_end_time_us", "paired_seeds",
                  "energy_change_pct", "turnaround_change_pct",
                  "slowdown_change_pct", "switches_change_pct"]


def integers(text, allowed=None):
    values = []
    for part in text.split(","):
        part = part.strip()
        if "-" in part and part.count("-") == 1 and part[0] != "-":
            first, last = (int(x) for x in part.split("-"))
            if first < 0 or last < first or last - first > 1000:
                raise ValueError("invalid numeric range")
            values.extend(range(first, last + 1))
        elif part:
            values.append(int(part))
    if not values or any(x < 0 for x in values):
        raise ValueError("expected non-negative comma-separated integers or ranges")
    if allowed is not None and not set(values).issubset(allowed):
        raise ValueError(f"allowed values: {sorted(allowed)}")
    return list(dict.fromkeys(values))


def replace_define(path, name, value):
    source = path.read_text()
    pat = rf"(?m)^(\s*#define\s+{re.escape(name)}\s+)[^\r\n]+"
    updated, n = re.subn(pat, lambda m: m.group(1) + value, source, count=1)
    if n != 1:
        raise RuntimeError(f"could not find one #define {name} in {path}")
    path.write_text(updated)


def build_simulator(repo, destination, quantum_ms, cores):
    destination.mkdir(parents=True)
    for source in [*repo.glob("*.cpp"), *repo.glob("*.h"), repo / "Makefile"]:
        shutil.copy2(source, destination / source.name)
    replace_define(destination / "scheduler.h", "TIME_QUANTUM", f"({quantum_ms} * TICK_US)")
    replace_define(destination / "core.h", "NUM_CORES", str(cores))
    result = subprocess.run(["make", "-s", "sim"], cwd=destination,
                            capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f"build failed for {cores} cores, {quantum_ms} ms:\n{result.stderr}")
    return destination / "sim"


def parse_kv(line):
    fields = {}
    for item in line.split()[1:]:
        if "=" in item:
            key, value = item.split("=", 1)
            fields[key] = value
    return fields


def run_simulator(simulator, fixture, mode, seed, timeout):
    row = {"status": "failed", "error": ""}
    try:
        result = subprocess.run([str(simulator), str(fixture), str(mode), str(seed), "--dump"],
                                capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        row["error"] = f"timeout after {timeout}s"
        return row
    if result.returncode:
        row["error"] = f"exit={result.returncode}: {result.stderr.strip()[:150]}"
        return row
    reports = [line for line in result.stdout.splitlines() if line.startswith("RESULT ")]
    if len(reports) != 1:
        row["error"] = f"expected one RESULT line; found {len(reports)}"
        return row
    metrics = parse_kv(reports[0])
    if metrics.get("status") != "ok":
        row["error"] = f"simulator status={metrics.get('status', 'missing')}"
        return row
    procs = [parse_kv(line) for line in result.stdout.splitlines()
             if line.startswith("PROC ")]
    try:
        count = int(metrics["processes"])
        completed = int(metrics["completed"])
        if count == 0 or count != completed or len(procs) != count:
            raise ValueError(f"incomplete process dump: {completed}/{count}, PROC={len(procs)}")
        for p in procs:
            if int(p["completion"]) < int(p["arrival"]) + int(p["work"]) + int(p["io_total"]):
                raise ValueError(f"PID={p['pid']} completed before CPU + I/O work")
        if mode == 1:
            expected_switches = sum(1 + int(p["io_count"]) for p in procs)
            if int(metrics["context_switches"]) != expected_switches:
                raise ValueError("cooperative context-switch invariant failed")
        values = {
            "energy_j": float(metrics["energy"]),
            "avg_turnaround_us": float(metrics["avg_turnaround"]),
            "avg_slowdown": float(metrics["avg_slowdown"]),
            "context_switches": int(metrics["context_switches"]),
            "end_time_us": int(metrics["end_time"]),
            "processes": count,
            "completed": completed,
        }
        if not all(math.isfinite(float(values[k])) for k in METRICS):
            raise ValueError("non-finite metric")
        row.update(values)
        row["status"] = "ok"
    except (ValueError, KeyError) as exc:
        row["error"] = str(exc)
    return row


def median(values):
    return statistics.median(values) if values else ""


def pct_change(new, old):
    return 100.0 * (new - old) / old if old else None


def fmt(x):
    return f"{x:+8.1f}%" if isinstance(x, (int, float)) else "     n/a"


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--repo", type=Path, default=Path.cwd(), help="repository root (default: current directory)")
    parser.add_argument("--out", type=Path, default=Path("tests/evaluation_results"),
                        help="CSV output directory, relative to repo (default: tests/evaluation_results)")
    parser.add_argument("--inputs", default=DEFAULT_INPUTS,
                        help="comma-separated names in tests/inputs, or 'all'")
    parser.add_argument("--seeds", default="0,1,2", help="seed offsets, e.g. 0,1,2 or 0-19")
    parser.add_argument("--modes", default="0,1,2,3", help="0=preemptive, 1=cooperative, 2=hybrid, 3=improved-preemptive")
    parser.add_argument("--timeout", type=int, default=60, help="seconds per simulation")
    args = parser.parse_args()
    repo = args.repo.resolve()
    output = (args.out if args.out.is_absolute() else repo / args.out).resolve()
    try:
        seeds = integers(args.seeds)
        modes = integers(args.modes, set(MODE_NAMES))
        input_dir = repo / "tests" / "inputs"
        if args.inputs == "all":
            fixtures = sorted(p for p in input_dir.iterdir() if p.is_file() and p.suffix not in {".md", ".csv", ".sh"})
        else:
            fixtures = [input_dir / name.strip() for name in args.inputs.split(",") if name.strip()]
        if not fixtures or any(not file.is_file() for file in fixtures):
            raise ValueError(f"missing workload(s): {[str(f) for f in fixtures if not f.is_file()]}")
        if args.timeout <= 0:
            raise ValueError("--timeout must be positive")
        for name in ["Makefile", "core.h", "scheduler.h", "main.cpp"]:
            if not (repo / name).is_file():
                raise ValueError(f"missing {name}; pass --repo pointing to your project root")
    except (ValueError, OSError) as exc:
        parser.error(str(exc))

    output.mkdir(parents=True, exist_ok=True)
    rows = []
    with tempfile.TemporaryDirectory(prefix="eec-quantum-cores-") as temp:
        for config, quantum, cores in CONFIGS:
            print(f"Building {config}: {quantum} ms quantum, {cores} cores", flush=True)
            sim = build_simulator(repo, Path(temp) / config, quantum, cores)
            for fixture in fixtures:
                for mode in modes:
                    for seed in seeds:
                        result = run_simulator(sim, fixture, mode, seed, args.timeout)
                        result.update(config=config, quantum_ms=quantum, cores=cores,
                                      input=fixture.name, mode=MODE_NAMES[mode], seed=seed)
                        rows.append(result)
                        if result["status"] != "ok":
                            print(f"  FAIL {fixture.name}, {MODE_NAMES[mode]}, seed={seed}: {result['error']}",
                                  file=sys.stderr, flush=True)

    with (output / "runs.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, RUN_FIELDS, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)

    successful = {(r["config"], r["input"], r["mode"], r["seed"]): r
                  for r in rows if r["status"] == "ok"}
    summary_rows = []
    console = {}
    for config, quantum, cores in CONFIGS:
        for fixture in fixtures:
            for mode in modes:
                mode_name = MODE_NAMES[mode]
                selected = [r for r in rows if r["config"] == config
                            and r["input"] == fixture.name and r["mode"] == mode_name
                            and r["status"] == "ok"]
                pairs = [(r, successful.get(("baseline", fixture.name, mode_name, r["seed"])))
                         for r in selected]
                pairs = [(a, b) for a, b in pairs if b]
                delta = {metric: [v for a, b in pairs if (v := pct_change(a[metric], b[metric])) is not None]
                         for metric in METRICS}
                sr = {
                    "config": config, "quantum_ms": quantum, "cores": cores,
                    "input": fixture.name, "mode": mode_name, "n_ok": len(selected),
                    "median_energy_j": median([r["energy_j"] for r in selected]),
                    "median_turnaround_us": median([r["avg_turnaround_us"] for r in selected]),
                    "median_slowdown": median([r["avg_slowdown"] for r in selected]),
                    "median_context_switches": median([r["context_switches"] for r in selected]),
                    "median_end_time_us": median([r["end_time_us"] for r in selected]),
                    "paired_seeds": len(pairs),
                    "energy_change_pct": median(delta["energy_j"]),
                    "turnaround_change_pct": median(delta["avg_turnaround_us"]),
                    "slowdown_change_pct": median(delta["avg_slowdown"]),
                    "switches_change_pct": median(delta["context_switches"]),
                }
                summary_rows.append(sr)
                key = (config, mode_name)
                console.setdefault(key, {metric: [] for metric in METRICS})
                for metric in METRICS:
                    console[key][metric].extend(delta[metric])

    with (output / "summary.csv").open("w", newline="") as f:
        writer = csv.DictWriter(f, SUMMARY_FIELDS)
        writer.writeheader()
        writer.writerows(summary_rows)

    print("\nMedian paired change vs baseline (8 cores, 10 ms); NEGATIVE = LOWER metric")
    print("Each median pools percentage changes per matched workload and seed.\n")
    print(f"{'Configuration':<16} {'Mode':<12} {'Energy':>10} {'Turnaround':>11} {'Slowdown':>10} {'Switches':>10}")
    print("-" * 77)
    for config, _, _ in CONFIGS:
        for mode in modes:
            name = MODE_NAMES[mode]
            delta = console[(config, name)]
            values = [fmt(median(delta[m])) for m in METRICS]
            print(f"{config:<16} {name:<12} {values[0]:>10} {values[1]:>11} {values[2]:>10} {values[3]:>10}")

    failed = [r for r in rows if r["status"] != "ok"]
    print(f"\n{len(rows) - len(failed)}/{len(rows)} successful runs")
    print(f"Detailed runs:        {output / 'runs.csv'}")
    print(f"Per-workload medians: {output / 'summary.csv'}")
    if failed:
        print(f"WARNING: {len(failed)} failed runs. Inspect the error column in runs.csv.", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
