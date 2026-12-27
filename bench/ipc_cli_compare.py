#!/usr/bin/env python3
"""Measure tinyjit-ipc-cli process startup against the full tj CLI.

The per-call CLI timings include Python's subprocess.run overhead (about the
same floor as /usr/bin/true) so the relative delta is what matters for an
agent that executes one shell command per task.  Direct Zygote IPC is shown
as the persistent-host lower bound.
"""

import argparse
import os
import random
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CLI = os.path.join(ROOT, "tinyjit-ipc-cli")
TJ = os.path.join(ROOT, "tj")
APP = os.path.join(ROOT, "bench", "startup_ports", "startup_zygote.tj")
MAGIC = 0x544A5A59
VERSION = 1


def recv_exact(sock, n):
    out = bytearray()
    while len(out) < n:
        b = sock.recv(n - len(out))
        if not b:
            raise RuntimeError("zygote connection closed early")
        out += b
    return bytes(out)


def direct_ipc(sock_path):
    fn = b"noop_task"
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(sock_path)
        s.sendall(
            struct.pack("<3I", MAGIC, VERSION, len(fn)) + fn +
            struct.pack("<2I", 0, 0)
        )
        hdr = recv_exact(s, 28)
        magic, version, status, _, reslen, outlen, errlen = (
            struct.unpack("<7I", hdr)
        )
        if magic != MAGIC or version != VERSION or status != 0:
            raise RuntimeError("direct zygote call failed")
        if reslen + outlen + errlen:
            recv_exact(s, reslen + outlen + errlen)
    finally:
        s.close()


def run_cmd(cmd, env=None):
    p = subprocess.run(
        cmd,
        cwd=ROOT,
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=False,
    )
    if p.returncode != 0:
        raise RuntimeError(f"command failed ({p.returncode}): {cmd}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=60)
    args = ap.parse_args()
    if args.runs < 5:
        ap.error("--runs must be >= 5")
    for binary in (CLI, TJ):
        if not os.path.exists(binary):
            raise SystemExit(f"missing {binary}; run make first")

    with tempfile.TemporaryDirectory(prefix="tj-ipc-cli-bench-") as td:
        sock_path = os.path.join(td, "zygote.sock")
        server = subprocess.Popen(
            [TJ, "--jit-threshold", "4", "--zygote", sock_path, APP],
            cwd=ROOT,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            for _ in range(300):
                if os.path.exists(sock_path):
                    break
                if server.poll() is not None:
                    raise RuntimeError("zygote server exited early")
                time.sleep(0.01)
            else:
                raise RuntimeError("zygote server did not create socket")

            # Set the env socket once in the benchmark process so every spawn
            # uses the same inherited environment; this avoids Python
            # rebuilding an env array only for the env test.
            os.environ["TINYJIT_SOCKET"] = sock_path
            cmds = {
                "true baseline": lambda: run_cmd(["/usr/bin/true"]),
                "tinyjit-ipc-cli --version": lambda: run_cmd([CLI, "--version"]),
                "tinyjit-ipc-cli (socket arg)": lambda: run_cmd(
                    [CLI, sock_path, "noop_task"]
                ),
                "tinyjit-ipc-cli (env)": lambda: run_cmd(
                    [CLI, "noop_task"]
                ),
                "tj --zygote-call": lambda: run_cmd(
                    [TJ, "--zygote-call", sock_path, "noop_task"]
                ),
                "direct IPC (Python host)": lambda: direct_ipc(sock_path),
            }
            # Interleave command order to reduce drift from machine load.
            order = [name for _ in range(args.runs) for name in cmds]
            random.Random(20261225).shuffle(order)
            samples = {name: [] for name in cmds}
            for name in order:
                t0 = time.perf_counter_ns()
                cmds[name]()
                samples[name].append((time.perf_counter_ns() - t0) / 1e6)

            print(
                f"tinyjit-ipc-cli size: {os.path.getsize(CLI)} bytes; "
                f"runs={args.runs} (interleaved)"
            )
            print(
                f"{'path':30s} {'min':>8s} {'p50':>8s} "
                f"{'p90':>8s} {'mean':>8s}  (ms)"
            )
            for name in cmds:
                xs = sorted(samples[name])
                p50 = statistics.median(xs)
                p90 = xs[min(len(xs) - 1, int(len(xs) * 0.9))]
                print(
                    f"{name:30s} {xs[0]:8.3f} {p50:8.3f} "
                    f"{p90:8.3f} {statistics.mean(xs):8.3f}"
                )
        finally:
            server.send_signal(signal.SIGTERM)
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait(timeout=5)
    return 0


if __name__ == "__main__":
    sys.exit(main())
