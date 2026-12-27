#!/usr/bin/env python3
"""Benchmark startup + 100 random-number file write/read cycles per runtime."""

import argparse
import os
import re
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTS = os.path.join(ROOT, "temp", "ports")
BUILD = os.path.join(ROOT, "temp", "build")
STATE = os.path.join(ROOT, "temp", "state.txt")
ZY_MAGIC = 0x544A5A59
ZY_VERSION = 1
EXPECTED = b"ok 100\n"
TIME_RSS_FLAG = "-l" if sys.platform == "darwin" else "-v"


def run(cmd, timeout=120):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=timeout)


def build(cmd):
    p = run(cmd, timeout=300)
    if p.returncode != 0:
        raise RuntimeError(
            f"build failed: {' '.join(cmd)}\n"
            f"{p.stdout.decode('utf-8', 'replace')}\n"
            f"{p.stderr.decode('utf-8', 'replace')}"
        )


def recv_exact(sock, n):
    chunks = []
    while n:
        b = sock.recv(n)
        if not b:
            raise RuntimeError("zygote connection closed early")
        chunks.append(b)
        n -= len(b)
    return b"".join(chunks)


def zygote_call(sock_path, fn_name):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(30)
    try:
        s.connect(sock_path)
        fb = fn_name.encode("utf-8")
        req = (
            struct.pack("<3I", ZY_MAGIC, ZY_VERSION, len(fb))
            + fb
            + struct.pack("<2I", 0, 0)
        )
        s.sendall(req)
        hdr = recv_exact(s, 28)
        magic, version, status, has_result, reslen, outlen, errlen = (
            struct.unpack("<7I", hdr)
        )
        if magic != ZY_MAGIC or version != ZY_VERSION:
            raise RuntimeError("bad zygote response")
        payload = recv_exact(s, reslen + outlen + errlen)
        out = payload[reslen:reslen + outlen]
        err = payload[reslen + outlen:]
        if status != 0:
            raise RuntimeError(err.decode("utf-8", "replace"))
        return out, has_result
    finally:
        s.close()


def measure_process(cmd, runs, warmups=2):
    for _ in range(warmups):
        p = run(cmd)
        if p.returncode != 0:
            raise RuntimeError(
                f"warmup failed: {' '.join(cmd)}\n"
                f"{p.stderr.decode('utf-8', 'replace')}"
            )
        if p.stdout != EXPECTED:
            raise RuntimeError(
                f"output mismatch for {' '.join(cmd)}: "
                f"{p.stdout!r} != {EXPECTED!r}"
            )
    times = []
    for _ in range(runs):
        t0 = time.perf_counter()
        p = run(cmd)
        elapsed = time.perf_counter() - t0
        if p.returncode != 0:
            raise RuntimeError(
                f"run failed: {' '.join(cmd)}\n"
                f"{p.stderr.decode('utf-8', 'replace')}"
            )
        if p.stdout != EXPECTED:
            raise RuntimeError(
                f"output mismatch for {' '.join(cmd)}: "
                f"{p.stdout!r} != {EXPECTED!r}"
            )
        times.append(elapsed * 1000.0)
    return times


def measure_ipc(sock_path, runs, warmups=2):
    for _ in range(warmups):
        out, _ = zygote_call(sock_path, "run_task")
        if out != EXPECTED:
            raise RuntimeError(f"zygote output mismatch: {out!r}")
    times = []
    for _ in range(runs):
        t0 = time.perf_counter()
        out, _ = zygote_call(sock_path, "run_task")
        elapsed = time.perf_counter() - t0
        if out != EXPECTED:
            raise RuntimeError(f"zygote output mismatch: {out!r}")
        times.append(elapsed * 1000.0)
    return times


def summarize(times):
    return min(times), statistics.median(times), statistics.mean(times)


def parse_rss(stderr):
    text = (
        stderr.decode("utf-8", "replace")
        if isinstance(stderr, (bytes, bytearray))
        else stderr
    )
    m = re.search(r"(\d+)\s+maximum resident set size", text)
    if m:
        return int(m.group(1))
    m = re.search(r"Maximum resident set size \(kbytes\):\s*(\d+)", text)
    if m:
        return int(m.group(1)) * 1024
    raise RuntimeError(
        f"cannot parse peak RSS:\n{text}"
    )


def measure_rss(cmd, runs=3):
    values = []
    for _ in range(runs):
        p = run(["/usr/bin/time", TIME_RSS_FLAG] + cmd)
        if p.returncode != 0:
            raise RuntimeError(
                f"RSS run failed: {' '.join(cmd)}\n"
                f"{p.stderr.decode('utf-8', 'replace')}"
            )
        if p.stdout != EXPECTED:
            raise RuntimeError(
                f"RSS output mismatch for {' '.join(cmd)}: "
                f"{p.stdout!r} != {EXPECTED!r}"
            )
        values.append(parse_rss(p.stderr))
    return max(values) / 1048576.0


def process_rss_mb(pid):
    p = subprocess.run(
        ["ps", "-o", "rss=", "-p", str(pid)],
        capture_output=True, text=True, check=False,
    )
    text = p.stdout.strip()
    if p.returncode != 0 or not text:
        return None
    return int(text.splitlines()[0].strip()) / 1024.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=15)
    ap.add_argument("--zygote-no-jit", action="store_true")
    args = ap.parse_args()

    tj = os.path.join(ROOT, "tj")
    if not os.path.exists(tj):
        raise SystemExit("run make first (missing ./tj)")
    os.makedirs(BUILD, exist_ok=True)
    if os.path.exists(STATE):
        os.unlink(STATE)

    build([os.environ.get("CXX", "clang++"), "-O2", "-std=c++17", "-o",
           os.path.join(BUILD, "run_task_cpp"),
           os.path.join(PORTS, "run_task.cpp")])
    build(["rustc", "-O", "-o", os.path.join(BUILD, "run_task_rs"),
           os.path.join(PORTS, "run_task.rs")])
    build(["go", "build", "-o", os.path.join(BUILD, "run_task_go"),
           os.path.join(PORTS, "run_task.go")])

    sock_path = os.path.join(ROOT, "temp", f"zygote_{os.getpid()}.sock")
    srv_out = open(os.path.join(BUILD, "zygote.out"), "wb")
    srv_err = open(os.path.join(BUILD, "zygote.err"), "wb")
    server_cmd = [tj, "--zygote", sock_path,
                  os.path.join("temp", "ports", "run_task_zygote.tj")]
    if args.zygote_no_jit:
        server_cmd.insert(1, "--no-jit")
    server = subprocess.Popen(
        server_cmd, cwd=ROOT, stdout=srv_out, stderr=srv_err
    )
    try:
        deadline = time.time() + 10.0
        while not os.path.exists(sock_path):
            if server.poll() is not None:
                raise RuntimeError("zygote server exited before socket ready")
            if time.time() > deadline:
                raise RuntimeError("zygote socket not ready")
            time.sleep(0.02)

        process_targets = [
            ("C++", [os.path.join(BUILD, "run_task_cpp")]),
            ("Rust", [os.path.join(BUILD, "run_task_rs")]),
            ("Go", [os.path.join(BUILD, "run_task_go")]),
            ("Python", ["python3", os.path.join("temp", "ports", "run_task.py")]),
            ("Node.js", ["node", os.path.join("temp", "ports", "run_task.mjs")]),
            ("Bun", ["bun", os.path.join("temp", "ports", "run_task.mjs")]),
            ("QuickJS", ["qjs", os.path.join("temp", "ports", "run_task_qjs.js")]),
        ]

        results = []
        ipc_times = measure_ipc(sock_path, args.runs)
        results.append(("TinyJIT IPC", summarize(ipc_times)))
        server_rss = []
        r0 = process_rss_mb(server.pid)
        if r0 is not None:
            server_rss.append(r0)
        for name, cmd in process_targets:
            times = measure_process(cmd, args.runs)
            results.append((name, summarize(times)))
        # Optional reference: TinyJIT cold process (not requested main row).
        cold_times = measure_process(
            [tj, os.path.join("temp", "ports", "run_task.tj")],
            args.runs,
        )
        results.append(("TinyJIT cold (ref)", summarize(cold_times)))
        r1 = process_rss_mb(server.pid)
        if r1 is not None:
            server_rss.append(r1)

        print(f"=== {args.runs} runs, 100 write/read cycles each ===")
        for name, (best, median, mean) in results:
            print(f"{name:<20} best {best:8.3f} ms  "
                  f"median {median:8.3f}  mean {mean:8.3f}")
        print("\n| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) |")
        print("| --- | ---: | ---: | ---: |")
        for name, (best, median, mean) in results:
            print(f"| {name} | {best:.3f} | {median:.3f} | {mean:.3f} |")

        print(f"\n=== Peak RSS ({TIME_RSS_FLAG}) ===")
        memory = []
        for name, cmd in process_targets:
            memory.append((name, measure_rss(cmd)))
        cold_rss = measure_rss([tj, os.path.join("temp", "ports", "run_task.tj")])
        memory.append(("TinyJIT cold (ref)", cold_rss))
        # The persistent Zygote parent is measured with ps; each forked child's
        # logical RSS is close to the cold TinyJIT worker, but read-only pages
        # are COW-shared with siblings/parent rather than physically duplicated.
        if not server_rss:
            r = process_rss_mb(server.pid)
            if r is not None:
                server_rss.append(r)
        ipc_parent_rss = max(server_rss) if server_rss else None

        print("| 实现 | 峰值 RSS (MB) |")
        print("| --- | ---: |")
        for name, mb in memory:
            print(f"| {name} | {mb:.2f} |")
        if ipc_parent_rss is not None:
            print(f"| TinyJIT IPC parent server | {ipc_parent_rss:.2f} |")
        print(
            f"\nTinyJIT IPC worker note: fork child shares parent pages via COW; "
            f"standalone worker reference RSS = {cold_rss:.2f} MB"
        )
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait(timeout=5)
        srv_out.close()
        srv_err.close()
        if os.path.exists(sock_path):
            try:
                os.unlink(sock_path)
            except OSError:
                pass


if __name__ == "__main__":
    main()
