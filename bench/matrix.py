#!/usr/bin/env python3
"""Run the matrix add + multiply benchmark on TinyJIT."""

import json
import os
import platform
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")
EXPECTED = {
    64: "36854 305097",
    128: "147446 461554",
    256: "589814 725811",
    512: "359280 876277",
}


def run_timed(n, interp=False):
    cmd = [TJ]
    if interp:
        cmd.append("--no-jit")
    cmd += ["--arg", str(n), os.path.join("bench", "matrix.tj")]
    time_cmd = ["/usr/bin/time", "-l"] if sys.platform == "darwin" else [
        "/usr/bin/time", "-v"]
    p = subprocess.run(
        time_cmd + cmd,
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=60,
    )
    if p.returncode != 0 or p.stdout.strip() != EXPECTED[n]:
        raise RuntimeError(
            f"failed n={n}: rc={p.returncode}, out={p.stdout!r}, err={p.stderr[-300:]}"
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


def main():
    if not os.path.exists(TJ):
        print("tj not found; run `make` first", file=sys.stderr)
        return 2
    print(f"TinyJIT matrix add+multiply benchmark — {platform.machine()} / {platform.platform()}")
    print("Flat int32 matrices; 3 runs, best wall + max RSS (512 interp is 1 run).\n")
    header = f"{'N':>5} {'mode':<8} {'best ms':>9} {'median ms':>10} {'peak RSS':>10}"
    print(header)
    print("-" * len(header))
    for n in (64, 128, 256, 512):
        for mode, interp in (("jit", False), ("interp", True)):
            reps = 1 if (n == 512 and interp) else 3
            runs = [run_timed(n, interp) for _ in range(reps)]
            times = [r[0] for r in runs]
            rss = max(r[1] for r in runs)
            print(
                f"{n:5d} {mode:<8} {min(times)*1000:9.1f} "
                f"{statistics.median(times)*1000:10.1f} {rss/1e6:9.1f}M"
            )
    p = subprocess.run(
        [TJ, "--arg", "512", "--json", "bench/matrix.tj"],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=60,
    )
    st = json.loads(p.stderr)
    h = st["heap"]
    j = st["jit"]
    print(
        f"\nN=512 JIT internals: native={j['code_bytes']} B in "
        f"{j['mapped_bytes']} B mapped, heap used={h['used_bytes']} B / "
        f"peak={h['peak_capacity_bytes']} B, GCs={h['gc_count']}, "
        f"aux={h['gc_aux_peak_bytes']} B, stack peak={st['stack']['peak_bytes']} B"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
