#!/usr/bin/env python3
"""Run the PLB knucleotide benchmark on TinyJIT."""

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


def run_timed(data_dir, name, expected, timeout=300):
    cmd = [
        TJ,
        "--str-arg",
        os.path.join(data_dir, name),
        os.path.join("bench", "knucleotide.tj"),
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
        raise RuntimeError(f"failed {name}: {p.stderr[-500:]}")
    if p.stdout.strip() != expected:
        raise RuntimeError(f"unexpected output for {name}")
    wall, rss = parse_time_output(p.stderr)
    if wall is None or rss is None:
        raise RuntimeError(f"cannot parse time output:\n{p.stderr}")
    return wall, rss


def run_stats(data_dir, name):
    p = subprocess.run(
        [
            TJ,
            "--json",
            "--str-arg",
            os.path.join(data_dir, name),
            os.path.join("bench", "knucleotide.tj"),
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
    data_dir = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.environ.get("PLB_KNU_DIR", "/tmp/plb_knu")
    )
    data_dir = os.path.abspath(data_dir)
    inputs = [
        ("250000_in", "250000_out"),
        ("2500000_in", "2500000_out"),
    ]
    for name, out in inputs:
        for f in (name, out):
            if not os.path.exists(os.path.join(data_dir, f)):
                print(f"missing {f} in {data_dir}", file=sys.stderr)
                return 2
    print(
        f"TinyJIT knucleotide benchmark — {platform.machine()} / "
        f"{platform.platform()}"
    )
    print(f"data: {data_dir}")
    print("Protocol: PLB knucleotide; 3 runs each; best wall + max peak RSS.\n")
    header = (
        f"{'input':<12} {'best ms':>9} {'median ms':>10} {'peak RSS':>10}"
    )
    print(header)
    print("-" * len(header))
    for name, out in inputs:
        expected = open(
            os.path.join(data_dir, out), encoding="utf-8"
        ).read().strip()
        runs = [run_timed(data_dir, name, expected) for _ in range(3)]
        times = [r[0] for r in runs]
        rss = max(r[1] for r in runs)
        print(
            f"{name:<12} {min(times)*1000:9.1f} "
            f"{statistics.median(times)*1000:10.1f} {rss/1e6:9.2f}M"
        )
    st = run_stats(data_dir, "2500000_in")
    h = st["heap"]
    j = st["jit"]
    print(
        f"\n2500000_in JIT internals: native={j['code_bytes']} B, "
        f"mapped={j['mapped_bytes']} B, heap peak={h['peak_capacity_bytes']} B, "
        f"GCs={h['gc_count']}, aux peak={h['gc_aux_peak_bytes']} B, "
        f"stack peak={st['stack']['peak_bytes']} B"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
