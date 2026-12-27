#!/usr/bin/env python3
"""Build and compare nsieve implementations with process time + peak RSS."""

import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTS = os.path.join(ROOT, "bench", "nsieve_ports")
BUILD = tempfile.mkdtemp(prefix="tj-nsieve-")
TIME_RSS_FLAG = "-l" if sys.platform == "darwin" else "-v"


def run(cmd, cwd=ROOT, timeout=180):
    return subprocess.run(cmd, cwd=cwd, text=True, capture_output=True,
                          timeout=timeout)


def build(cmd):
    p = run(cmd)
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
    out = None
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
        out = p.stdout
    return min(times), statistics.median(times), max(rss_values), out


def main():
    tj = os.path.join(ROOT, "tj")
    if not os.path.exists(tj):
        raise SystemExit("tj binary not found; run make first")

    bins = {}
    build([os.environ.get("CC", "clang"), "-O3", "-o", f"{BUILD}/c",
           f"{PORTS}/nsieve.c"])
    bins["c"] = f"{BUILD}/c"
    build([os.environ.get("CXX", "clang++"), "-O3", "-std=c++17", "-o",
           f"{BUILD}/cpp", f"{PORTS}/nsieve.cpp"])
    bins["cpp"] = f"{BUILD}/cpp"
    build(["go", "build", "-o", f"{BUILD}/go", f"{PORTS}/nsieve.go"])
    bins["go"] = f"{BUILD}/go"
    build(["rustc", "-O", "-o", f"{BUILD}/rust", f"{PORTS}/nsieve.rs"])
    bins["rust"] = f"{BUILD}/rust"
    os.makedirs(f"{BUILD}/java", exist_ok=True)
    build(["javac", "-d", f"{BUILD}/java", f"{PORTS}/nsieve.java"])

    targets = [
        ("TinyJIT JIT", lambda n: [tj, "--arg", str(n), "bench/nsieve.tj"]),
        ("TinyJIT interp", lambda n: [tj, "--no-jit", "--arg", str(n),
                                      "bench/nsieve.tj"]),
        ("C (clang -O3)", lambda n: [bins["c"], str(n)]),
        ("C++ (clang++ -O3, vector<bool>)", lambda n: [bins["cpp"], str(n)]),
        ("Rust (rustc -O, Vec<bool>)", lambda n: [bins["rust"], str(n)]),
        ("Go 1.22.4 ([]bool)", lambda n: [bins["go"], str(n)]),
        ("Java 20 (boolean[])", lambda n: ["java", "-cp", f"{BUILD}/java",
                                            "nsieve", str(n)]),
        ("Node.js 24.8.0 (Uint8Array)", lambda n: ["node",
                                                   f"{PORTS}/nsieve.js", str(n)]),
        ("Bun 1.1.21 (Uint8Array)", lambda n: ["bun",
                                               f"{PORTS}/nsieve.js", str(n)]),
        ("Deno 2.4.0 (Uint8Array)", lambda n: ["deno", "run", "--quiet",
                                               f"{PORTS}/nsieve.js", str(n)]),
        ("QuickJS 2026-06-04 (Uint8Array)",
         lambda n: ["qjs", "bench/nsieve_quickjs.js", str(n)]),
        ("Python 3.12.6 (list)", lambda n: ["python3", f"{PORTS}/nsieve.py",
                                             str(n)]),
        ("LuaJIT 2.1 (table)", lambda n: ["luajit", "bench/nsieve.lua",
                                           str(n)]),
        ("Lua 5.4.6 (table)", lambda n: ["lua", "bench/nsieve.lua", str(n)]),
    ]

    results = {}
    for inp in (10, 12):
        ref_p = run([bins["c"], str(inp)])
        if ref_p.returncode != 0:
            raise RuntimeError("C reference failed")
        expected = ref_p.stdout
        runs = 3 if inp == 10 else 2
        print(f"=== nsieve input {inp} (runs={runs}) ===", flush=True)
        results[inp] = {}
        for name, make_cmd in targets:
            cmd = make_cmd(inp)
            best, median, rss, _ = measure(cmd, expected, runs)
            results[inp][name] = (best * 1000.0, median * 1000.0, rss / 1048576.0)
            print(f"{name:<36} {best*1000:9.1f} ms  "
                  f"median {median*1000:9.1f}  RSS {rss/1048576.0:7.1f} MB",
                  flush=True)

    print("\n=== Markdown ===")
    for inp in (10, 12):
        print(f"\n#### 输入 {inp}\n")
        print("| 实现 | 最好时间 (ms) | 中位数 (ms) | 峰值 RSS (MB) |")
        print("| --- | ---: | ---: | ---: |")
        for name, _ in targets:
            best, med, rss = results[inp][name]
            print(f"| {name} | {best:.1f} | {med:.1f} | {rss:.1f} |")

    shutil.rmtree(BUILD, ignore_errors=True)


if __name__ == "__main__":
    main()
