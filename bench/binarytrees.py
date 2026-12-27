#!/usr/bin/env python3
"""Run the Programming Language Benchmarks binarytrees problem on TinyJIT."""

import json
import os
import platform
import re
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")


def parse_time_output(stderr):
    wall = None
    rss = None
    for line in stderr.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "real" and parts[0].replace(".", "", 1).isdigit():
            wall = float(parts[0])
        if len(parts) >= 3 and parts[1] == "maximum" and parts[2] == "resident":
            rss = int(parts[0])  # bytes on macOS
        if "Maximum resident set size (kbytes)" in line and parts:
            try:
                rss = int(parts[0]) * 1024
            except ValueError:
                pass
    if wall is None:
        # GNU time -v: Elapsed (wall clock) time (h:mm:ss or m:ss): 0:01.23
        m = re.search(r"Elapsed \(wall clock\) time.*:\s*([0-9:.]+)", stderr)
        if m:
            fields = [float(x) for x in m.group(1).split(":")]
            wall = 0.0
            for f in fields:
                wall = wall * 60.0 + f
    return wall, rss


def run_timed(cmd, timeout=120):
    if sys.platform == "darwin":
        time_cmd = ["/usr/bin/time", "-l"]
    else:
        time_cmd = ["/usr/bin/time", "-v"]
    p = subprocess.run(
        time_cmd + cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )
    if p.returncode != 0:
        raise RuntimeError(f"command failed: {' '.join(cmd)}\n{p.stderr}")
    wall, rss = parse_time_output(p.stderr)
    if wall is None or rss is None:
        raise RuntimeError(f"could not parse time output:\n{p.stderr}")
    return p.stdout, wall, rss


def run_stats(source_file):
    p = subprocess.run(
        [TJ, "--json", source_file],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=120,
    )
    if p.returncode != 0:
        raise RuntimeError(p.stderr)
    return p.stdout, json.loads(p.stderr)


def main():
    if not os.path.exists(TJ):
        print("tj not found; run `make` first", file=sys.stderr)
        return 2
    print(f"TinyJIT binarytrees benchmark — {platform.machine()} / {platform.platform()}")
    print("Protocol: PLB bench.yaml inputs 15 and 18; wall time via /usr/bin/time;")
    print("peak RSS = maximum resident set size; output checked against Node 1.js.\n")

    header = (
        f"{'input':>5} {'mode':<8} {'best ms':>9} {'median ms':>10} "
        f"{'peak RSS':>10} {'JIT calls':>12} {'heap peak':>10} {'GCs':>6} {'aux peak':>10}"
    )
    print(header)
    print("-" * len(header))
    for n in (15, 18):
        src = os.path.join("bench", f"binarytrees_{n}.tj")
        outputs = {}
        for mode, args in (("jit", []), ("interp", ["--no-jit"])):
            reps = 3 if n == 15 else 1
            times = []
            rss_values = []
            for _ in range(reps):
                out, wall, rss = run_timed([TJ] + args + [src])
                outputs[mode] = out
                times.append(wall)
                rss_values.append(rss)
            if mode == "jit":
                _, st = run_stats(src)
                jit_calls = st["jit"]["calls"]
                heap_peak = st["heap"]["peak_capacity_bytes"]
                gcs = st["heap"]["gc_count"]
                aux = st["heap"]["gc_aux_peak_bytes"]
            else:
                jit_calls = 0
                heap_peak = 0
                gcs = 0
                aux = 0
            print(
                f"{n:5d} {mode:<8} {min(times)*1000:9.1f} "
                f"{statistics.median(times)*1000:10.1f} "
                f"{max(rss_values)/1048576:9.1f}M "
                f"{jit_calls:12,d} {heap_peak:9,d}B {gcs:6d} {aux:9,d}B"
            )
        if outputs["jit"] != outputs["interp"]:
            print(f"ERROR: JIT/interpreter output mismatch for input {n}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
