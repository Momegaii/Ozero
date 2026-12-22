#!/usr/bin/env python3
"""Compare benchmark result files produced by tools/cpu-bench.py or by the
Linux/Windows payloads (same JSON shape).

Usage:
    python3 tools/bench-compare.py baseline.json candidate.json [candidate...]

Prints one row per workload with each candidate's median rate relative to the
baseline. A workload missing from a file is shown as `-` instead of being
silently dropped, so a host that cannot run a workload is visible.
"""
from __future__ import annotations

import json
import sys


def load(path: str) -> dict:
    with open(path) as handle:
        return json.load(handle)


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    baseline_path, candidate_paths = argv[1], argv[2:]
    baseline = load(baseline_path)
    candidates = [(path, load(path)) for path in candidate_paths]

    names = sorted(set(baseline["workloads"]) |
                   {name for _, data in candidates for name in data["workloads"]})

    def meta(data: dict) -> str:
        info = data.get("meta", {})
        parts = [info.get("target", "?")]
        for key in ("cpu_model", "smp", "runs_completed"):
            if info.get(key) is not None:
                parts.append(f"{key}={info[key]}")
        return " ".join(parts)

    print(f"baseline: {baseline_path} ({meta(baseline)})")
    for path, data in candidates:
        print(f"candidate: {path} ({meta(data)})")
    print()

    header = f"{'workload':<10} {'unit':<9} {'baseline':>14}"
    for index, _ in enumerate(candidates):
        header += f" {'cand' + str(index + 1):>14} {'ratio':>8}"
    print(header)
    print("-" * len(header))

    for name in names:
        base = baseline["workloads"].get(name)
        base_rate = base["median"] if base else None
        unit = base["unit"] if base else ""
        row = f"{name:<10} {unit:<9}"
        row += f" {base_rate:>14}" if base_rate is not None else f" {'-':>14}"
        for _, data in candidates:
            entry = data["workloads"].get(name)
            if entry is None:
                row += f" {'-':>14} {'-':>8}"
                continue
            rate = entry["median"]
            if not unit:
                unit = entry["unit"]
            if entry["unit"] != unit:
                ratio = "unit-mismatch"
            elif base_rate and rate:
                factor = (base_rate / rate if unit == "ns" else rate / base_rate)
                ratio = f"{factor:.2f}x"
            else:
                ratio = "-"
            row += f" {rate:>14} {ratio:>8}"
        print(row)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
