#!/usr/bin/env python3
"""Small, dependency-free benchmark + memory report for TinyJIT."""

import json
import os
import statistics
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")


def run_program(source, args, stdin=True):
    cmd = [TJ] + args + (["-"] if stdin else [])
    t0 = time.perf_counter()
    proc = subprocess.run(
        cmd,
        input=source if stdin else None,
        text=True,
        capture_output=True,
        cwd=ROOT,
        timeout=120,
    )
    elapsed = time.perf_counter() - t0
    if proc.returncode != 0:
        raise RuntimeError(f"command failed: {' '.join(cmd)}\n{proc.stderr}")
    return proc.stdout.strip(), proc.stderr, elapsed


FIB = """\
fn fib(n) {
  if (n < 2) { return n; }
  return fib(n - 1) + fib(n - 2);
}
print(fib(28));
"""

LOOP = """\
let i = 0;
let x = 1;
while (i < 3000000) {
  x = (x * 3 + i) % 1000003;
  i = i + 1;
}
print(x);
"""

CHURN = """\
fn rec(n) {
  let s = "n" + str(n % 97);
  let a = [n % 31, n % 17, s];
  let o = {x: a[0], y: a[1], t: s};
  return o.x + o.y + len(o.t);
}
let i = 0;
let acc = 0;
while (i < 30000) {
  acc = (acc + rec(i)) % 1000003;
  i = i + 1;
}
print(acc);
"""

COLD = """\
let i = 0;
let s = 0;
while (i < 10) { s = s + i; i = i + 1; }
print(s);
"""


def best_time(source, args, repeats=3):
    times = []
    out = None
    for _ in range(repeats):
        out, _, elapsed = run_program(source, args)
        times.append(elapsed)
    return out, min(times), statistics.median(times)


def stats_for(source, args):
    out, err, _ = run_program(source, args + ["--json"])
    return out, json.loads(err)


def fmt_int(n):
    return f"{n:,}"


def main():
    if not os.path.exists(TJ):
        print("tj binary not found; run `make` first", file=sys.stderr)
        return 2

    workloads = [
        ("fib(28) recursive", FIB),
        ("3M-iteration loop", LOOP),
        ("30k alloc/churn", CHURN),
    ]

    print("TinyJIT benchmark (best of 3 process runs, default threshold 64)")
    print()
    header = (
        f"{'workload':<20} {'interp ms':>10} {'jit ms':>9} {'speedup':>8} "
        f"{'jit code':>9} {'pages':>6} {'stack peak':>11} {'heap cap':>9} {'GCs':>5}"
    )
    print(header)
    print("-" * len(header))
    for name, src in workloads:
        _, t_int, _ = best_time(src, ["--no-jit"])
        out_j, t_jit, _ = best_time(src, [])
        out_i, _, _ = run_program(src, ["--no-jit"])
        if out_i != out_j:
            raise RuntimeError(f"output mismatch for {name}: {out_i!r} vs {out_j!r}")
        _, st = stats_for(src, [])
        speed = t_int / t_jit if t_jit else 0.0
        print(
            f"{name:<20} {t_int*1000:10.1f} {t_jit*1000:9.1f} {speed:7.2f}x "
            f"{st['jit']['code_bytes']:8d}B {st['jit']['chunks']:6d} "
            f"{st['stack']['peak_bytes']:10d}B {st['heap']['capacity_bytes']:8d}B "
            f"{st['heap']['gc_count']:5d}"
        )

    # Lazy JIT memory: a cold loop pays zero executable pages.
    _, cold = stats_for(COLD, [])
    _, hot = stats_for(LOOP, [])
    print()
    print("JIT mapping is demand-driven")
    print(
        f"  cold 10-iteration loop : {fmt_int(cold['jit']['mapped_bytes'])} B "
        f"mapped, {fmt_int(cold['jit']['code_bytes'])} B native code"
    )
    print(
        f"  hot 3M-iteration loop  : {fmt_int(hot['jit']['mapped_bytes'])} B "
        f"mapped, {fmt_int(hot['jit']['code_bytes'])} B native code"
    )
    print(
        "  (Apple Silicon maps anonymous executable memory in 16 KiB pages; "
        "chunks are shared and filled first-fit.)"
    )
    print()

    # Allocation-heavy workload memory.
    _, churn = stats_for(CHURN, ["--gc-end"])
    h = churn["heap"]
    print("Churn workload after --gc-end")
    print(
        f"  allocations={fmt_int(h['allocations'])}, GCs={fmt_int(h['gc_count'])}, "
        f"live={fmt_int(h['live_words'] * 4)} B, capacity={fmt_int(h['capacity_bytes'])} B, "
        f"objects in heap={fmt_int(h['objects'])}, GC aux peak={fmt_int(h['gc_aux_peak_bytes'])} B"
    )
    print(
        f"  value stack peak={fmt_int(churn['stack']['peak_bytes'])} B, "
        f"JIT code={fmt_int(churn['jit']['code_bytes'])} B in "
        f"{churn['jit']['funcs_jit']} function(s)"
    )
    print()

    layout_path = os.path.join(ROOT, "bench", "layout.tj")
    with open(layout_path, "r", encoding="utf-8") as f:
        layout_src = f.read()
    layout_out, layout = stats_for(layout_src, [])
    lh = layout["heap"]
    print("Layout demonstration (bench/layout.tj, measured before end-of-run sweep)")
    print(f"  output: {layout_out}")
    print(
        f"  heap payload: {fmt_int(lh['used_bytes'])} B "
        f"(100-value array + 30-field object + 10 strings), "
        f"heap capacity: {fmt_int(lh['capacity_bytes'])} B, "
        f"stack peak: {fmt_int(layout['stack']['peak_bytes'])} B"
    )
    print(
        "  expected payload: 404 B array + 184 B object + 240 B strings = 828 B"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
