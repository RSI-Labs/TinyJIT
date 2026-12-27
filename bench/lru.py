#!/usr/bin/env python3
"""Run the PLB lru benchmark on TinyJIT."""

import json
import os
import platform
import re
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")

EXPECTED = {
    (100, 500000): "48413\n451587",
    (1000, 1000000): "100135\n899865",
    (1000, 3000000): "301110\n2698890",
}


def parse_time_output(stderr):
    wall = None
    rss = None
    for line in stderr.splitlines():
        parts = line.split()
        if (
            len(parts) >= 2
            and parts[1] == "real"
            and parts[0].replace(".", "", 1).isdigit()
        ):
            wall = float(parts[0])
        if (
            len(parts) >= 3
            and parts[1] == "maximum"
            and parts[2] == "resident"
        ):
            rss = int(parts[0])
        if "Maximum resident set size (kbytes)" in line and parts:
            try:
                rss = int(parts[0]) * 1024
            except ValueError:
                pass
    if wall is None:
        m = re.search(
            r"Elapsed \(wall clock\) time.*:\s*([0-9:.]+)", stderr
        )
        if m:
            wall = 0.0
            for field in m.group(1).split(":"):
                wall = wall * 60.0 + float(field)
    return wall, rss


def run_timed(size, n, interp=False, timeout=300):
    cmd = [TJ]
    if interp:
        cmd.append("--no-jit")
    cmd += [
        "--arg",
        str(size),
        "--arg",
        str(n),
        os.path.join("bench", "lru.tj"),
    ]
    time_cmd = ["/usr/bin/time", "-l"] if sys.platform == "darwin" else [
        "/usr/bin/time", "-v"]
    p = subprocess.run(
        time_cmd + cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )
    if p.returncode != 0:
        raise RuntimeError(f"failed {size} {n}: {p.stderr[-500:]}")
    if p.stdout.strip() != EXPECTED[(size, n)]:
        raise RuntimeError(
            f"unexpected output for {size} {n}: {p.stdout!r}"
        )
    wall, rss = parse_time_output(p.stderr)
    if wall is None or rss is None:
        raise RuntimeError(f"cannot parse time output:\n{p.stderr}")
    return wall, rss


def run_stats(size, n):
    p = subprocess.run(
        [
            TJ,
            "--json",
            "--arg",
            str(size),
            "--arg",
            str(n),
            os.path.join("bench", "lru.tj"),
        ],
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
    print(f"TinyJIT lru benchmark — {platform.machine()} / {platform.platform()}")
    print("Protocol: PLB lru; 3 runs each; best wall + max peak RSS.\n")
    header = (
        f"{'size':>5} {'n':>9} {'mode':<6} {'best ms':>9} "
        f"{'median ms':>10} {'peak RSS':>10}"
    )
    print(header)
    print("-" * len(header))
    for size, n in ((100, 500000), (1000, 1000000), (1000, 3000000)):
        runs = [run_timed(size, n, False) for _ in range(3)]
        times = [r[0] for r in runs]
        rss = max(r[1] for r in runs)
        print(
            f"{size:5d} {n:9d} {'jit':<6} {min(times)*1000:9.1f} "
            f"{statistics.median(times)*1000:10.1f} {rss/1e6:9.2f}M"
        )
    st = run_stats(1000, 3000000)
    h = st["heap"]
    j = st["jit"]
    print(
        f"\n1000 3000000 JIT internals: native={j['code_bytes']} B, "
        f"mapped={j['mapped_bytes']} B, heap peak={h['peak_capacity_bytes']} B, "
        f"GCs={h['gc_count']}, aux peak={h['gc_aux_peak_bytes']} B, "
        f"stack peak={st['stack']['peak_bytes']} B"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
