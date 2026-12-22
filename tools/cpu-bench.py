#!/usr/bin/env python3
"""Collect Ozero CPU benchmark results from repeated QEMU boots.

Boots build/ozero.iso in QEMU, waits for the `bench complete` marker, parses
every `OZERO: bench ...` line, and writes an aggregate JSON file. Runs are
independent boots so a single bad run shows up as a missing sample instead of
silently skewing a mean.

Usage:
    python3 tools/cpu-bench.py --runs 5 --smp 2 --cpu qemu64 \
        --out docs/comparison/results/ozero-bios-qemu64-smp2.json
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

BENCH_RE = re.compile(
    r"(?:OZERO: )?bench name=(?P<name>\S+) unit=(?P<unit>\S+) ops=(?P<ops>\d+) "
    r"ns=(?P<ns>\d+) ops_per_sec=(?P<rate>\d+)"
)
SKIP_RE = re.compile(
    r"(?:OZERO: )?bench name=(?P<name>\S+) skipped=(?P<reason>\S+)")
CLOCK_RE = re.compile(
    r"(?:OZERO: )?bench clock tsc_hz=(?P<hz>\d+) invariant=(?P<inv>yes|no)"
)
COMPLETE = "bench complete"


def qemu_version(qemu: str) -> str:
    try:
        out = subprocess.run([qemu, "--version"], capture_output=True, text=True,
                             check=False)
        return out.stdout.splitlines()[0] if out.stdout else "unknown"
    except OSError:
        return "unknown"


def run_once(args) -> tuple[dict, list[str], bool]:
    log = tempfile.NamedTemporaryFile(prefix="ozero-bench-", suffix=".log",
                                      delete=False)
    log.close()
    cmd = [
        args.qemu, "-machine", "q35", "-accel", "tcg", "-cpu", args.cpu, "-smp", str(args.smp),
        "-m", args.memory, "-cdrom", args.iso, "-boot", "d", "-display", "none",
        "-serial", f"file:{log.name}", "-monitor", "none", "-no-reboot",
        "-no-shutdown",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    deadline = time.time() + args.timeout
    complete = False
    try:
        while time.time() < deadline:
            if proc.poll() is not None:
                break
            with open(log.name, "r", errors="replace") as handle:
                if COMPLETE in handle.read():
                    complete = True
                    break
            time.sleep(0.2)
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()

    samples: dict[str, dict] = {}
    skipped: list[str] = []
    clock: dict = {}
    with open(log.name, "r", errors="replace") as handle:
        for line in handle:
            match = BENCH_RE.search(line)
            if match:
                name = match.group("name")
                samples[name] = {
                    "unit": match.group("unit"),
                    "ops": int(match.group("ops")),
                    "ns": int(match.group("ns")),
                    "ops_per_sec": int(match.group("rate")),
                }
                continue
            match = SKIP_RE.search(line)
            if match:
                skipped.append(f"{match.group('name')}:{match.group('reason')}")
                continue
            match = CLOCK_RE.search(line)
            if match:
                clock = {"tsc_hz": int(match.group("hz")),
                         "invariant": match.group("inv") == "yes"}
    if args.keep_logs:
        keep = os.path.join(args.keep_logs,
                            f"run-{args.cpu}-smp{args.smp}-{int(time.time())}.log")
        os.makedirs(args.keep_logs, exist_ok=True)
        shutil.copyfile(log.name, keep)
    os.unlink(log.name)
    return {"samples": samples, "skipped": skipped, "clock": clock}, \
        [s for s in skipped], complete


def parse_logs(args) -> int:
    collected: dict[str, list[dict]] = {}
    skipped: set[str] = set()
    clock: dict = {}
    completed = 0
    requested = 0
    for path in args.parse:
        with open(path, "r", errors="replace") as handle:
            text = handle.read()
        # A host log may contain several concatenated runs. Count each start,
        # but only parse complete blocks; ignore a trailing partial run.
        requested += text.count("bench start")
        complete_blocks = text.split(COMPLETE)[:-1]
        completed += len(complete_blocks)
        for block in complete_blocks:
            for line in block.splitlines():
                match = BENCH_RE.search(line)
                if match:
                    collected.setdefault(match.group("name"), []).append({
                        "unit": match.group("unit"),
                        "ops": int(match.group("ops")),
                        "ns": int(match.group("ns")),
                        "ops_per_sec": int(match.group("rate")),
                    })
                    continue
                match = SKIP_RE.search(line)
                if match:
                    skipped.add(f"{match.group('name')}:{match.group('reason')}")
                    continue
                match = CLOCK_RE.search(line)
                if match:
                    clock = {"tsc_hz": int(match.group("hz")),
                             "invariant": match.group("inv") == "yes"}
    workloads = {}
    for name, samples in sorted(collected.items()):
        unit = samples[0]["unit"]
        values = [s["ns"] if unit == "ns" else s["ops_per_sec"]
                  for s in samples]
        median = statistics.median(values)
        workloads[name] = {
            "unit": unit,
            "runs": len(samples),
            "median": int(median),
            "min": min(values),
            "max": max(values),
            "spread_pct": round((max(values) - min(values)) * 100 / median, 2)
                          if median else None,
            "samples": values,
        }
    payload = {
        "meta": {
            "target": args.target,
            "runs_requested": requested if requested else completed,
            "runs_completed": completed,
            "clock": clock,
            "skipped": sorted(skipped),
        },
        "workloads": workloads,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as handle:
        json.dump(payload, handle, indent=2, sort_keys=True)
        handle.write("\n")
    print(f"wrote {args.out}")
    expected = requested if requested else completed
    return 0 if completed == expected else 1


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--smp", type=int, default=2)
    parser.add_argument("--cpu", default="qemu64")
    parser.add_argument("--memory", default="512M")
    parser.add_argument("--iso", default="build/ozero.iso")
    parser.add_argument("--qemu", default=os.environ.get("QEMU",
                                                         "qemu-system-x86_64"))
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument("--out", required=True)
    parser.add_argument("--target", default="ozero")
    parser.add_argument("--keep-logs", default="")
    parser.add_argument("--parse", nargs="+", default=None,
                        help="parse existing log files instead of booting")
    args = parser.parse_args()

    if args.parse:
        return parse_logs(args)

    if not os.path.exists(args.iso):
        print(f"error: ISO not found: {args.iso}", file=sys.stderr)
        return 2
    if shutil.which(args.qemu) is None:
        print(f"error: {args.qemu} not installed", file=sys.stderr)
        return 2

    collected: dict[str, list[dict]] = {}
    skipped: set[str] = set()
    clock: dict = {}
    completed = 0
    for index in range(args.runs):
        result, run_skipped, complete = run_once(args)
        completed += 1 if complete else 0
        skipped.update(run_skipped)
        if result["clock"]:
            clock = result["clock"]
        if complete:
            for name, sample in result["samples"].items():
                collected.setdefault(name, []).append(sample)
        print(f"run {index + 1}/{args.runs}: "
              f"{'complete' if complete else 'INCOMPLETE'} "
              f"workloads={len(result['samples'])}", flush=True)

    workloads = {}
    for name, samples in sorted(collected.items()):
        unit = samples[0]["unit"]
        values = [s["ns"] if unit == "ns" else s["ops_per_sec"]
                  for s in samples]
        median = statistics.median(values)
        workloads[name] = {
            "unit": unit,
            "runs": len(samples),
            "median": int(median),
            "min": min(values),
            "max": max(values),
            "spread_pct": round((max(values) - min(values)) * 100 / median, 2)
                          if median else None,
            "samples": values,
        }

    payload = {
        "meta": {
            "target": "ozero",
            "qemu": qemu_version(args.qemu),
            "cpu_model": args.cpu,
            "smp": args.smp,
            "memory": args.memory,
            "iso": args.iso,
            "runs_requested": args.runs,
            "runs_completed": completed,
            "clock": clock,
            "skipped": sorted(skipped),
        },
        "workloads": workloads,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as handle:
        json.dump(payload, handle, indent=2, sort_keys=True)
        handle.write("\n")
    print(f"wrote {args.out}")
    if completed != args.runs:
        print(f"warning: {args.runs - completed} run(s) did not reach the "
              f"benchmark marker", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
