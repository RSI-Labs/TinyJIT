#!/usr/bin/env python3
"""Compare object/GC binarytrees with the raw_ptr/raw_slice arena version."""

import json
import os
import platform
import statistics
import subprocess
import sys

import binarytrees as bt

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")


def stats_for(src):
    p = subprocess.run(
        [TJ, "--json", src],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=180,
    )
    if p.returncode != 0:
        raise RuntimeError(p.stderr)
    return p.stdout, json.loads(p.stderr)


def main():
    print(f"TinyJIT binarytrees raw memory comparison — {platform.machine()} / {platform.platform()}")
    print("raw_ptr<int>/raw_slice<int> arena vs object/GC baseline; JIT default threshold 64")
    print()
    header = (
        f"{'input':>5} {'impl':<10} {'best ms':>9} {'median ms':>10} "
        f"{'RSS MiB':>8} {'heap peak':>11} {'allocs':>12} {'GCs':>5} "
        f"{'JIT code':>9} {'mapped':>8}"
    )
    print(header)
    print("-" * len(header))
    for n, reps in ((15, 5), (18, 3)):
        outputs = {}
        for impl, src in (
            ("object", os.path.join("bench", f"binarytrees_{n}.tj")),
            ("raw", os.path.join("bench", f"binarytrees_raw_{n}.tj")),
        ):
            times = []
            rss_values = []
            for _ in range(reps):
                out, wall, rss = bt.run_timed([TJ, src], timeout=180)
                outputs[impl] = out
                times.append(wall)
                rss_values.append(rss)
            _, st = stats_for(src)
            hb = st["heap"]
            jb = st["jit"]
            print(
                f"{n:5d} {impl:<10} {min(times)*1000:9.1f} "
                f"{statistics.median(times)*1000:10.1f} "
                f"{max(rss_values)/1048576:8.2f} "
                f"{hb['peak_capacity_bytes']:10,d}B {hb['allocations']:12,d} "
                f"{hb['gc_count']:5d} {jb['code_bytes']:8,d}B "
                f"{jb['mapped_bytes']:7,d}B"
            )
        if outputs["object"] != outputs["raw"]:
            print(f"ERROR: output mismatch for input {n}", file=sys.stderr)
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
