#!/usr/bin/env python3
"""Compare startup + tiny machine-info/file-read workload across runtimes."""

import argparse
import os
import shutil
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTS = os.path.join(ROOT, "bench", "startup_ports")
BUILD = tempfile.mkdtemp(prefix="tj-startup-")
ZY_MAGIC = 0x544A5A59
ZY_VERSION = 1


def run(cmd, timeout=60):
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
    left = n
    while left:
        b = sock.recv(left)
        if not b:
            raise RuntimeError("zygote connection closed early")
        chunks.append(b)
        left -= len(b)
    return b"".join(chunks)


def zygote_ipc(sock_path, fn_name):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(15)
    try:
        s.connect(sock_path)
        fb = fn_name.encode("utf-8")
        req = (struct.pack("<3I", ZY_MAGIC, ZY_VERSION, len(fb)) + fb +
               struct.pack("<2I", 0, 0))
        s.sendall(req)
        hdr = recv_exact(s, 28)
        magic, version, status, has_result, reslen, outlen, errlen = (
            struct.unpack("<7I", hdr)
        )
        if magic != ZY_MAGIC or version != ZY_VERSION:
            raise RuntimeError("bad zygote response header")
        payload = recv_exact(s, reslen + outlen + errlen)
        res = payload[:reslen]
        out = payload[reslen:reslen + outlen]
        err = payload[reslen + outlen:]
        if status != 0:
            raise RuntimeError(
                f"zygote task failed ({status}): "
                f"{err.decode('utf-8', 'replace')}"
            )
        return out, res, has_result
    finally:
        s.close()


def measure_process(cmd, expected, runs, warmups=2):
    for _ in range(warmups):
        p = run(cmd)
        if p.returncode != 0:
            raise RuntimeError(
                f"warmup failed: {' '.join(cmd)}\n"
                f"{p.stderr.decode('utf-8', 'replace')}"
            )
        if p.stdout != expected:
            raise RuntimeError(
                f"output mismatch for {' '.join(cmd)}:\n"
                f"{p.stdout!r}\nexpected:\n{expected!r}"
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
        if p.stdout != expected:
            raise RuntimeError(
                f"output mismatch for {' '.join(cmd)}:\n"
                f"{p.stdout!r}\nexpected:\n{expected!r}"
            )
        times.append(elapsed * 1000.0)
    return times


def measure_zygote_ipc(sock_path, fn_name, expected, runs, warmups=2):
    for _ in range(warmups):
        out, _res, _has = zygote_ipc(sock_path, fn_name)
        if out != expected:
            raise RuntimeError(
                f"zygote IPC output mismatch for {fn_name}: {out!r}"
            )
    times = []
    for _ in range(runs):
        t0 = time.perf_counter()
        out, _res, _has = zygote_ipc(sock_path, fn_name)
        elapsed = time.perf_counter() - t0
        if out != expected:
            raise RuntimeError(
                f"zygote IPC output mismatch for {fn_name}: {out!r}"
            )
        times.append(elapsed * 1000.0)
    return times


def stats_line(times):
    return min(times), statistics.median(times), statistics.mean(times)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=30)
    args = ap.parse_args()

    tj = os.path.join(ROOT, "tj")
    if not os.path.exists(tj):
        raise SystemExit("tj binary not found; run make first")

    build([os.environ.get("CC", "clang"), "-O2", "-o",
           f"{BUILD}/startup_c", f"{PORTS}/startup.c"])
    build([os.environ.get("CXX", "clang++"), "-O2", "-std=c++17", "-o",
           f"{BUILD}/startup_cpp", f"{PORTS}/startup.cpp"])
    build(["rustc", "-O", "-o", f"{BUILD}/startup_rs",
           f"{PORTS}/startup.rs"])
    build(["go", "build", "-o", f"{BUILD}/startup_go",
           f"{PORTS}/startup.go"])
    os.makedirs(f"{BUILD}/java", exist_ok=True)
    build(["javac", "-d", f"{BUILD}/java", f"{PORTS}/startup.java"])

    ref = run([f"{BUILD}/startup_c"])
    if ref.returncode != 0:
        raise RuntimeError("C reference failed")
    expected = ref.stdout

    sock_path = os.path.join(BUILD, "zygote.sock")
    server_out = open(f"{BUILD}/zygote.server.out", "wb")
    server_err = open(f"{BUILD}/zygote.server.err", "wb")
    server = subprocess.Popen(
        [tj, "--zygote", sock_path, "bench/startup_ports/startup_zygote.tj"],
        cwd=ROOT, stdout=server_out, stderr=server_err,
    )
    try:
        deadline = time.time() + 10.0
        while not os.path.exists(sock_path):
            if server.poll() is not None:
                server_err.flush()
                with open(f"{BUILD}/zygote.server.err", "rb") as f:
                    msg = f.read().decode("utf-8", "replace")
                raise RuntimeError(f"zygote server exited early:\n{msg}")
            if time.time() > deadline:
                raise RuntimeError("zygote server did not create socket")
            time.sleep(0.02)

        targets = [
            ("TinyJIT cold process", lambda: [tj,
             "bench/startup_ports/startup.tj"]),
            ("TinyJIT Zygote CLI", lambda: [tj, "--zygote-call", sock_path,
             "startup_task"]),
            ("C (clang -O2)", lambda: [f"{BUILD}/startup_c"]),
            ("C++ (clang++ -O2)", lambda: [f"{BUILD}/startup_cpp"]),
            ("Rust (rustc -O)", lambda: [f"{BUILD}/startup_rs"]),
            ("Go", lambda: [f"{BUILD}/startup_go"]),
            ("Java", lambda: ["java", "-cp", f"{BUILD}/java", "startup"]),
            ("Node.js", lambda: ["node", "bench/startup_ports/startup.mjs"]),
            ("Bun", lambda: ["bun", "bench/startup_ports/startup.mjs"]),
            ("Deno", lambda: ["deno", "run", "--quiet",
             "--allow-read=/etc/hosts", "bench/startup_ports/startup.mjs"]),
            ("QuickJS", lambda: ["qjs", "bench/startup_ports/startup_qjs.js"]),
            ("Python", lambda: ["python3", "bench/startup_ports/startup.py"]),
        ]

        results = []
        ipc_times = measure_zygote_ipc(
            sock_path, "startup_task", expected, args.runs
        )
        best, median, mean = stats_line(ipc_times)
        results.append(("TinyJIT Zygote IPC", best, median, mean))
        print(f"{'TinyJIT Zygote IPC':<24} {best:8.3f} ms  "
              f"median {median:8.3f}  mean {mean:8.3f}", flush=True)

        for name, make_cmd in targets:
            times = measure_process(make_cmd(), expected, args.runs)
            best, median, mean = stats_line(times)
            results.append((name, best, median, mean))
            print(f"{name:<24} {best:8.3f} ms  "
                  f"median {median:8.3f}  mean {mean:8.3f}", flush=True)

        noop_times = measure_zygote_ipc(
            sock_path, "noop_task", b"", args.runs
        )
        nb, nm, na = stats_line(noop_times)
        print(f"{'TinyJIT Zygote noop IPC':<24} {nb:8.3f} ms  "
              f"median {nm:8.3f}  mean {na:8.3f}", flush=True)

        print("\n=== Markdown ===\n")
        print("| 实现 | 最好 (ms) | 中位数 (ms) | 平均 (ms) |")
        print("| --- | ---: | ---: | ---: |")
        for name, best, median, mean in results:
            print(f"| {name} | {best:.3f} | {median:.3f} | {mean:.3f} |")
        print(f"| TinyJIT Zygote noop IPC | {nb:.3f} | {nm:.3f} | {na:.3f} |")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait(timeout=5)
        server_out.close()
        server_err.close()
        shutil.rmtree(BUILD, ignore_errors=True)


if __name__ == "__main__":
    main()
