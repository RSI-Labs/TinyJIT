#!/usr/bin/env python3
"""Reference pattern: an AI agent starts and manages a TinyJIT zygote over IPC."""

import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
from zygote_client import ZygoteClient  # noqa: E402


class TinyJitZygoteSupervisor:
    """Start one warm TinyJIT parent and reuse it across agent tasks."""

    def __init__(self, app_path, tj_bin=None, startup_timeout=10.0,
                 server_args=()):
        self.app_path = str(Path(app_path).resolve())
        self.tj_bin = str(tj_bin or (ROOT / "tj"))
        self.startup_timeout = startup_timeout
        self.server_args = list(server_args)
        self._prepare_workdir()
        self._stderr = None
        self._proc = None
        self.client = None

    def _prepare_workdir(self):
        self._workdir = tempfile.mkdtemp(prefix="tj-agent-")
        self.socket_path = os.path.join(self._workdir, "zygote.sock")
        self._stderr_path = os.path.join(self._workdir, "zygote.stderr")

    def start(self):
        if self._proc is not None:
            return self
        if self._workdir is None:
            self._prepare_workdir()
        try:
            return self._start()
        except BaseException:
            # __exit__ won't run if startup fails inside __enter__.
            self.stop()
            raise

    def _start(self):
        self._stderr = open(self._stderr_path, "wb")
        cmd = [self.tj_bin, *self.server_args, "--zygote",
               self.socket_path, self.app_path]
        self._proc = subprocess.Popen(
            cmd, cwd=str(ROOT), stdout=subprocess.DEVNULL,
            stderr=self._stderr,
        )
        deadline = time.monotonic() + self.startup_timeout
        while not os.path.exists(self.socket_path):
            if self._proc.poll() is not None:
                self._stderr.flush()
                err = Path(self._stderr_path).read_text(
                    encoding="utf-8", errors="replace"
                )
                raise RuntimeError(
                    f"TinyJIT zygote exited early ({self._proc.returncode}):\n{err}"
                )
            if time.monotonic() >= deadline:
                raise TimeoutError("TinyJIT zygote did not create socket")
            time.sleep(0.02)
        os.chmod(self._workdir, 0o700)
        self.client = ZygoteClient(self.socket_path, timeout=60.0)
        return self

    def call(self, function_name, int_args=(), str_arg=None, timeout=30.0):
        if self.client is None:
            self.start()
        self.client.timeout = timeout
        status, stdout, result, error = self.client.call(
            function_name, int_args, str_arg
        )
        if status != 0:
            raise RuntimeError(error.decode("utf-8", "replace"))
        return stdout, result

    def stop(self):
        if self.client is not None:
            self.client = None
        if self._proc is not None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self._proc.kill()
                self._proc.wait(timeout=5)
            self._proc = None
        if self._stderr is not None:
            self._stderr.close()
            self._stderr = None
        if self._workdir is not None:
            shutil.rmtree(self._workdir, ignore_errors=True)
            self._workdir = None

    def __enter__(self):
        return self.start()

    def __exit__(self, exc_type, exc, tb):
        self.stop()
        return False


def main():
    app = HERE / "zygote_app.tj"
    with TinyJitZygoteSupervisor(app) as zygote:
        out, result = zygote.call("add_task", int_args=[5])
        print("add_task stdout:", out.decode(), "result:", result.decode())
        out, result = zygote.call("greet_task", str_arg="agent")
        print(out.decode(), end="")
        print("greet_task result:", result.decode())


if __name__ == "__main__":
    main()
