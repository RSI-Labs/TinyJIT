#!/usr/bin/env python3
"""Small reference client for the TinyJIT Zygote Unix-socket protocol.

Usage:
  python3 examples/zygote_client.py SOCKET FUNCTION [--arg N ...] [--str-arg S]

For a low-latency supervisor, keep the Python process alive and call
ZygoteClient.call() in a loop instead of launching this script per task.
"""

import argparse
import socket
import struct
import sys

MAGIC = 0x544A5A59
VERSION = 1
MAX_FN = 1024
MAX_ARGS = 64
MAX_RESPONSE = 64 * 1024 * 1024


def _recv_exact(sock, n):
    chunks = []
    while n:
        chunk = sock.recv(n)
        if not chunk:
            raise RuntimeError("zygote connection closed before response")
        chunks.append(chunk)
        n -= len(chunk)
    return b"".join(chunks)


class ZygoteClient:
    def __init__(self, socket_path, timeout=30.0):
        self.socket_path = socket_path
        self.timeout = timeout

    def call(self, function_name, int_args=(), str_arg=None):
        """Run one task and return (status, stdout, result, error).

        One connection carries exactly one request/response pair.  The server
        forks a fresh COW child for every connection.
        """
        fn = function_name.encode("utf-8")
        if not (0 < len(fn) <= MAX_FN):
            raise ValueError("invalid function name length")
        if len(int_args) > MAX_ARGS:
            raise ValueError("too many integer arguments")
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        try:
            s.connect(self.socket_path)
            request = bytearray()
            request += struct.pack("<3I", MAGIC, VERSION, len(fn))
            request += fn
            request += struct.pack("<I", len(int_args))
            for value in int_args:
                request += struct.pack("<i", int(value))
            if str_arg is None:
                request += struct.pack("<I", 0)
            else:
                raw = str_arg.encode("utf-8")
                request += struct.pack("<2I", 1, len(raw))
                request += raw
            s.sendall(request)

            header = _recv_exact(s, 28)
            magic, version, status, has_result, reslen, outlen, errlen = (
                struct.unpack("<7I", header)
            )
            if magic != MAGIC or version != VERSION:
                raise RuntimeError("bad zygote response magic/version")
            if reslen + outlen + errlen > MAX_RESPONSE:
                raise RuntimeError("zygote response too large")
            payload = _recv_exact(s, reslen + outlen + errlen)
            result = payload[:reslen]
            stdout = payload[reslen:reslen + outlen]
            error = payload[reslen + outlen:]
            return status, stdout, result if has_result else None, error
        finally:
            s.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("socket")
    ap.add_argument("function")
    ap.add_argument("--arg", action="append", type=int, default=[])
    ap.add_argument("--str-arg", default=None)
    args = ap.parse_args()

    client = ZygoteClient(args.socket)
    try:
        status, stdout, result, error = client.call(
            args.function, args.arg, args.str_arg
        )
    except Exception as exc:
        print(f"zygote client error: {exc}", file=sys.stderr)
        return 2

    if stdout:
        sys.stdout.buffer.write(stdout)
        sys.stdout.buffer.flush()
    if status == 0 and result is not None:
        sys.stdout.buffer.write(result + b"\n")
        sys.stdout.buffer.flush()
    if error:
        sys.stderr.buffer.write(error)
        if not error.endswith(b"\n"):
            sys.stderr.buffer.write(b"\n")
        sys.stderr.buffer.flush()
    return 0 if status == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
