#!/usr/bin/env python3
"""CI latency-regression gate.

Runs the benchmark, extracts overall p99, and fails (exit 1) if it exceeds
baseline_p99_ns * (1 + epsilon) from bench/baseline.json. The baseline is
committed and updated CONSCIOUSLY in PRs, never automatically.

Usage: latency_gate.py <bench-binary> [--baseline bench/baseline.json]
"""

import json
import re
import subprocess
import sys
from pathlib import Path


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: latency_gate.py <bench-binary> [--baseline FILE]")
        return 2
    bench = sys.argv[1]
    baseline_path = Path("bench/baseline.json")
    if "--baseline" in sys.argv:
        baseline_path = Path(sys.argv[sys.argv.index("--baseline") + 1])

    baseline = json.loads(baseline_path.read_text())
    limit = baseline["p99_ns"] * (1 + baseline["epsilon"])

    out = subprocess.run(
        [bench, "--book", "pooled", "--ops", str(baseline.get("ops", 1_000_000))],
        capture_output=True, text=True, check=True,
    ).stdout
    print(out)

    match = re.search(r"^overall\s+n=\s*\d+\s+p50=\s*\d+ ns\s+p99=\s*(\d+) ns", out, re.M)
    if not match:
        print("gate: could not parse overall p99 from bench output")
        return 2
    p99 = int(match.group(1))

    allocs = re.search(r"heap allocations inside timed loop: (\d+)", out)
    if allocs and int(allocs.group(1)) != 0:
        print(f"gate: FAIL — hot path allocated ({allocs.group(1)} allocations)")
        return 1

    print(f"gate: measured p99={p99} ns, baseline={baseline['p99_ns']} ns, "
          f"limit={limit:.0f} ns (epsilon={baseline['epsilon']})")
    if p99 > limit:
        print("gate: FAIL — p99 latency regression")
        return 1
    print("gate: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
