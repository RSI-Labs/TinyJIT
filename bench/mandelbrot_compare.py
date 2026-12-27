#!/usr/bin/env python3
"""Build and compare scalar Mandelbrot ports with process time + peak RSS."""

import argparse
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTS = os.path.join(ROOT, "bench", "mandelbrot_ports")
BUILD = tempfile.mkdtemp(prefix="tj-mandelbrot-")
TIME_RSS_FLAG = "-l" if sys.platform == "darwin" else "-v"


def run(cmd, timeout=600):
    return subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True,
                          timeout=timeout)


def build(cmd):
    p = run(cmd, timeout=300)
    if p.returncode != 0:
        raise RuntimeError(f"build failed: {' '.join(cmd)}\n{p.stderr}")


def parse_rss(stderr):
    m = re.search(r"(\d+)\s+maximum resident set size", stderr)
    if m:
        return int(m.group(1))
    m = re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", stderr)
    if m:
        return int(m.group(1)) * 1024
    return None


def measure(cmd, expected, runs):
    times = []
    rss_values = []
    for _ in range(runs):
        t0 = time.perf_counter()
        p = run(["/usr/bin/time", TIME_RSS_FLAG] + cmd)
        elapsed = time.perf_counter() - t0
        if p.returncode != 0:
            raise RuntimeError(
                f"run failed: {' '.join(cmd)}\nstdout={p.stdout}\nstderr={p.stderr}")
        if p.stdout != expected:
            raise RuntimeError(
                f"output mismatch for {' '.join(cmd)}:\n{p.stdout}\nexpected:\n{expected}")
        rss = parse_rss(p.stderr)
        if rss is None:
            raise RuntimeError(f"cannot parse RSS:\n{p.stderr}")
        times.append(elapsed)
        rss_values.append(rss)
    return min(times), statistics.median(times), max(rss_values)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--inputs", default="1000")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--skip-slow", action="store_true")
    args = ap.parse_args()
    inputs = [int(x) for x in args.inputs.split(",") if x.strip()]

    tj = os.path.join(ROOT, "tj")
    if not os.path.exists(tj):
        raise SystemExit("tj binary not found; run make first")

    build([os.environ.get("CC", "clang"), "-O3", "-ffp-contract=off", "-o",
           f"{BUILD}/c", f"{PORTS}/mandelbrot.c"])
    bin_c = f"{BUILD}/c"
    build([os.environ.get("CXX", "clang++"), "-O3", "-ffp-contract=off",
           "-std=c++17", "-o", f"{BUILD}/cpp", f"{PORTS}/mandelbrot.cpp"])
    bin_cpp = f"{BUILD}/cpp"
    build(["go", "build", "-o", f"{BUILD}/go", f"{PORTS}/mandelbrot.go"])
    bin_go = f"{BUILD}/go"
    build(["rustc", "-O", "-o", f"{BUILD}/rust", f"{PORTS}/mandelbrot.rs"])
    bin_rs = f"{BUILD}/rust"
    os.makedirs(f"{BUILD}/java", exist_ok=True)
    build(["javac", "-d", f"{BUILD}/java", f"{PORTS}/mandelbrot.java"])

    targets = [
        ("TinyJIT JIT", True,
         lambda n: [tj, "--arg", str(n), "bench/mandelbrot.tj"]),
        ("TinyJIT interp", True,
         lambda n: [tj, "--no-jit", "--arg", str(n), "bench/mandelbrot.tj"]),
        ("C (clang -O3)", False, lambda n: [bin_c, str(n)]),
        ("C++ (clang++ -O3)", False, lambda n: [bin_cpp, str(n)]),
        ("Rust (rustc -O)", False, lambda n: [bin_rs, str(n)]),
        ("Go 1.22.4", False, lambda n: [bin_go, str(n)]),
        ("Java 20", False, lambda n: ["java", "-cp", f"{BUILD}/java",
                                       "mandelbrot", str(n)]),
        ("Node.js 24.8.0", False,
         lambda n: ["node", f"{PORTS}/mandelbrot.js", str(n)]),
        ("Bun 1.1.21", False,
         lambda n: ["bun", f"{PORTS}/mandelbrot.js", str(n)]),
        ("Deno 2.4.0", False,
         lambda n: ["deno", "run", "--quiet", f"{PORTS}/mandelbrot.js", str(n)]),
        ("QuickJS 2026-06-04", True,
         lambda n: ["qjs", f"{PORTS}/mandelbrot.js", str(n)]),
        ("Python 3.12.6", True,
         lambda n: ["python3", f"{PORTS}/mandelbrot.py", str(n)]),
    ]
    known_hashes = {
        1000: "b21351ceb0292c4e755e911918e40cd9",
        5000: "6d36f1f6378f34eb52f92d118912b22f",
    }

    results = {}
    for n in inputs:
        ref = run([bin_c, str(n)])
        if ref.returncode != 0:
            raise RuntimeError("C reference failed")
        expected = ref.stdout
        if n in known_hashes and known_hashes[n] not in expected:
            raise RuntimeError(f"reference hash mismatch for input {n}:\n{expected}")
        print(f"=== mandelbrot input {n} (runs={args.runs}) ===", flush=True)
        results[n] = {}
        for name, slow, make_cmd in targets:
            if args.skip_slow and slow and n > 1000:
                continue
            cmd = make_cmd(n)
            best, med, rss = measure(cmd, expected, args.runs)
            results[n][name] = (best * 1000.0, med * 1000.0, rss / 1048576.0)
            print(f"{name:<24} {best*1000:10.1f} ms  "
                  f"median {med*1000:10.1f}  RSS {rss/1048576.0:8.1f} MB",
                  flush=True)

    print("\n=== Markdown ===")
    for n in inputs:
        print(f"\n#### 输入 {n}\n")
        print("| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |")
        print("| --- | ---: | ---: | ---: |")
        for name, slow, _ in targets:
            if name not in results[n]:
                continue
            best, med, rss = results[n][name]
            print(f"| {name} | {best:.1f} | {med:.1f} | {rss:.1f} |")

    shutil.rmtree(BUILD, ignore_errors=True)


if __name__ == "__main__":
    main()
