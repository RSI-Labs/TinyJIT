#!/usr/bin/env python3
"""Run the PLB nbody benchmark on TinyJIT."""

import json
import os
import platform
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")

EXPECTED_LAST = {
    1000: "-0.169087605",
    10000: "-0.169016441",
    500000: "-0.169096567",
    5000000: "-0.169083134",
}


def run_timed(n, interp=False):
    cmd = [TJ]
    if interp:
        cmd.append("--no-jit")
    cmd += ["--arg", str(n), os.path.join("bench", "nbody.tj")]
    time_cmd = ["/usr/bin/time", "-l"] if sys.platform == "darwin" else [
        "/usr/bin/time", "-v"]
    p = subprocess.run(
        time_cmd + cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=300,
    )
    lines = p.stdout.strip().splitlines()
    if p.returncode != 0 or len(lines) != 2 or lines[0] != "-0.169075164":
        raise RuntimeError(f"failed n={n}: {p.stderr[-400:]}")
    if n in EXPECTED_LAST and lines[1] != EXPECTED_LAST[n]:
        raise RuntimeError(
            f"unexpected output for n={n}: {lines[1]!r}, "
            f"expected {EXPECTED_LAST[n]!r}"
        )
    wall = None
    rss = None
    for line in p.stderr.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "real":
            wall = float(parts[0])
        if len(parts) >= 3 and parts[1] == "maximum" and parts[2] == "resident":
            rss = int(parts[0])
        if "Maximum resident set size (kbytes)" in line:
            rss = int(parts[0]) * 1024
    if wall is None or rss is None:
        raise RuntimeError(f"cannot parse time output:\n{p.stderr}")
    return wall, rss


def run_stats(n):
    p = subprocess.run(
        [TJ, "--arg", str(n), "--json", "bench/nbody.tj"],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=300,
    )
    if p.returncode != 0:
        raise RuntimeError(p.stderr)
    return json.loads(p.stderr)


def main():
    if not os.path.exists(TJ):
        print("tj not found; run `make` first", file=sys.stderr)
        return 2
    inputs = [int(x) for x in sys.argv[1:]] or [1000, 10000, 500000, 5000000]
    print(f"TinyJIT nbody benchmark — {platform.machine()} / {platform.platform()}")
    print("3 runs for small inputs, 1 run for formal inputs; best wall + max peak RSS.\n")
    header = f"{'input':>8} {'mode':<8} {'best ms':>10} {'median ms':>10} {'peak RSS':>10}"
    print(header)
    print("-" * len(header))
    for n in inputs:
        for mode, interp in (("jit", False), ("interp", True)):
            reps = 3 if n <= 10000 else 1
            runs = [run_timed(n, interp) for _ in range(reps)]
            times = [r[0] for r in runs]
            rss = max(r[1] for r in runs)
            print(
                f"{n:8d} {mode:<8} {min(times)*1000:10.1f} "
                f"{statistics.median(times)*1000:10.1f} {rss/1e6:9.1f}M"
            )
    st = run_stats(1000)
    h = st["heap"]
    j = st["jit"]
    print(
        f"\ninput 1000 JIT internals: native={j['code_bytes']} B, "
        f"heap peak={h['peak_capacity_bytes']} B, GCs={h['gc_count']}, "
        f"aux peak={h['gc_aux_peak_bytes']} B, "
        f"tracked={st['totals']['tracked_allocation_bytes']} B"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
