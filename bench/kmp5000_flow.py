#!/usr/bin/env python3
"""KMP-5000 whole-flow benchmark: package load + 30 parallel compile/run tasks.

Each language gets the full 5000-function KMP package. For C/Rust/Go the
package is built once as a reusable library; then 30 distinct task scripts
(different inputs/partitions) are compiled+linked and run in parallel.
Interpreted languages load source in each of 30 parallel runtimes. TinyJIT
shared cache shares one mmap artifact across 30 clients and JIT-compiles lazily.
Scheme C also shares compiled JIT native-code blobs through the same daemon.

Metrics captured for the entire flow (compile + run):
  * CPU total, CPU average per task, max task CPU, max process CPU
  * memory max concurrent peak (sampled sum RSS of active processes)
  * memory average concurrent (time-weighted sampled sum RSS)
  * memory total (sum of per-process peak RSS), average memory per task

For compiled languages (C/Rust/Go/Zig) a separate pure run-only phase also
executes the 30 already-built task binaries concurrently with no compiler
processes active, recording run-only CPU and memory alongside the
compile+run flow metrics.
"""

import argparse
import ctypes
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmp500_compare as base
import kmp5000_recompile as rec

ROOT = base.ROOT
TJ = base.TJ

TARGETS = [
    ("c", "C (clang -O3)"),
    ("rust", "Rust (rustc -O)"),
    ("go", "Go 1.22.4"),
    ("zig", "Zig 0.15.2"),
    ("python", "Python 3.12 (source)"),
    ("bun", "Bun 1.1.21"),
    ("node", "Node.js 24.8.0"),
    ("lua", "Lua 5.4.6 (source)"),
    ("luajit", "LuaJIT 2.1 (source)"),
    ("tinyjit", "TinyJIT standalone"),
    ("tinyjit-cache", "TinyJIT shared cache+JIT"),
]


# ---------------------------------------------------------------------------
# Fast per-process RSS reader for memory sampler
# ---------------------------------------------------------------------------
if sys.platform == "darwin":
    class _ProcTaskInfo(ctypes.Structure):
        _fields_ = [
            ("virtual_size", ctypes.c_uint64),
            ("resident_size", ctypes.c_uint64),
            ("total_user", ctypes.c_uint64),
            ("total_system", ctypes.c_uint64),
            ("threads_user", ctypes.c_uint64),
            ("threads_system", ctypes.c_uint64),
            ("policy", ctypes.c_int32),
            ("faults", ctypes.c_int32),
            ("pageins", ctypes.c_int32),
            ("cow_faults", ctypes.c_int32),
            ("messages_sent", ctypes.c_int32),
            ("messages_received", ctypes.c_int32),
            ("syscalls_mach", ctypes.c_int32),
            ("syscalls_unix", ctypes.c_int32),
            ("csw", ctypes.c_int32),
            ("threadnum", ctypes.c_int32),
            ("numrunning", ctypes.c_int32),
            ("priority", ctypes.c_int32),
        ]

    _libproc = ctypes.CDLL("/usr/lib/libproc.dylib")
    _pti_buf = _ProcTaskInfo()
    _pti_size = ctypes.sizeof(_pti_buf)

    def get_rss_bytes(pid):
        r = _libproc.proc_pidinfo(
            int(pid), 4, 0, ctypes.byref(_pti_buf), _pti_size
        )
        if r <= 0:
            return 0
        return int(_pti_buf.resident_size)

    def child_pids(pid):
        buf = (ctypes.c_int32 * 1024)()
        n = _libproc.proc_listchildpids(
            int(pid), buf, ctypes.sizeof(buf)
        )
        if n <= 0:
            return []
        return [int(x) for x in buf[:n] if x > 0]
else:
    _PAGE_SIZE = os.sysconf("SC_PAGE_SIZE") if hasattr(os, "sysconf") else 4096

    def get_rss_bytes(pid):
        try:
            with open(f"/proc/{int(pid)}/statm", "r", encoding="ascii") as f:
                parts = f.read().split()
            if len(parts) >= 2:
                return int(parts[1]) * _PAGE_SIZE
        except OSError:
            pass
        try:
            p = subprocess.run(
                ["ps", "-o", "rss=", "-p", str(int(pid))],
                capture_output=True,
                text=True,
                check=False,
            )
            if p.returncode == 0 and p.stdout.strip():
                return int(p.stdout.strip().split()[0]) * 1024
        except Exception:
            pass
        return 0

    def child_pids(pid):
        try:
            with open(
                f"/proc/{int(pid)}/task/{int(pid)}/children",
                "r",
                encoding="ascii",
            ) as f:
                return [int(x) for x in f.read().split()]
        except OSError:
            return []


class MemoryTracker:
    def __init__(self, interval=0.005):
        self.interval = interval
        self.lock = threading.Lock()
        self.active = set()
        self.samples = []
        self.peak_bytes = 0
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.t0 = 0.0

    def start(self):
        self.t0 = time.perf_counter()
        self.thread.start()

    def add(self, pid):
        with self.lock:
            self.active.add(int(pid))

    def remove(self, pid):
        with self.lock:
            self.active.discard(int(pid))

    def _sample(self):
        with self.lock:
            roots = list(self.active)
        pids = set()
        queue = list(roots)
        while queue and len(pids) < 4096:
            pid = queue.pop()
            if pid <= 0 or pid in pids:
                continue
            pids.add(pid)
            for child in child_pids(pid):
                if child not in pids:
                    queue.append(child)
        total = 0
        for pid in pids:
            total += get_rss_bytes(pid)
        t = time.perf_counter() - self.t0
        with self.lock:
            self.samples.append((t, total))
            if total > self.peak_bytes:
                self.peak_bytes = total

    def _run(self):
        while not self.stop_event.wait(self.interval):
            self._sample()

    def stop(self):
        self.stop_event.set()
        self.thread.join()
        self._sample()
        # Time-weighted average of sampled concurrent RSS.
        with self.lock:
            samples = list(self.samples)
        area = 0.0
        span = 0.0
        prev_t = 0.0
        prev_val = 0
        for t, val in samples:
            if t < prev_t:
                continue
            dt = t - prev_t
            if dt > 0:
                area += (prev_val + val) * 0.5 * dt
                span += dt
            prev_t = t
            prev_val = val
        avg = area / span if span > 0 else 0.0
        return self.peak_bytes, avg, samples


def run_tracked(
    cmd,
    tracker,
    cwd=ROOT,
    env=None,
    capture_stdout=False,
    timeout=600,
):
    t0 = time.perf_counter()
    with tempfile.TemporaryFile() as errf:
        p = subprocess.Popen(
            cmd,
            cwd=cwd,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE if capture_stdout else subprocess.DEVNULL,
            stderr=errf,
        )
        tracker.add(p.pid)
        try:
            ru, status = base.reap_child(p, timeout=timeout)
        finally:
            tracker.remove(p.pid)
        code = os.waitstatus_to_exitcode(status)
        p.returncode = code
        out = b""
        if capture_stdout and p.stdout:
            out = p.stdout.read()
            p.stdout.close()
        wall = time.perf_counter() - t0
        if code != 0:
            errf.seek(0)
            err = errf.read().decode("utf-8", "replace")
            raise RuntimeError(
                f"command failed ({code}): {' '.join(cmd)}\nstderr:\n{err}"
            )
    cpu_user = ru.ru_utime if ru is not None else 0.0
    cpu_sys = ru.ru_stime if ru is not None else 0.0
    maxrss = base.maxrss_bytes(ru) if ru is not None else 0
    return {
        "wall_s": wall,
        "cpu_user_s": cpu_user,
        "cpu_sys_s": cpu_sys,
        "cpu_s": cpu_user + cpu_sys,
        "max_rss_bytes": maxrss,
        "stdout": out.decode("utf-8", "replace").strip() if capture_stdout else "",
    }


def generate_flow_artifacts(
    files, build_dir, functions, partitions, repeats, text_len, same_fid=None
):
    """Create per-task scripts for compiled languages and Go module layout."""
    compiled_scripts = {"c": [], "rust": [], "go": [], "zig": []}
    for job, (start, count) in enumerate(partitions):
        c_src = rec.c_script_source(
            functions, job, repeats, text_len, start, count, same_fid
        )
        c_path = os.path.join(build_dir, f"flow_c_task_{job:03d}.c")
        with open(c_path, "w", encoding="utf-8") as f:
            f.write(c_src)
        compiled_scripts["c"].append(c_path)

        r_src = rec.rust_script_source(
            functions, job, repeats, text_len, start, count, same_fid
        ).replace("mod kmp500_pkg;", "extern crate kmp500_pkg;")
        r_path = os.path.join(build_dir, f"flow_rust_task_{job:03d}.rs")
        with open(r_path, "w", encoding="utf-8") as f:
            f.write(r_src)
        compiled_scripts["rust"].append(r_path)

        go_base = rec.go_script_source(
            functions, job, repeats, text_len, start, count, same_fid
        )
        go_src = go_base.replace(
            'import "fmt"', 'import (\n\t"fmt"\n\t"kmpflow/kmp500pkg"\n)'
        ).replace("kmp500Funcs", "kmp500pkg.Funcs")
        go_path = os.path.join(build_dir, f"flow_go_task_{job:03d}.go")
        with open(go_path, "w", encoding="utf-8") as f:
            f.write(go_src)
        compiled_scripts["go"].append(go_path)

        z_src = rec.zig_script_source(
            functions, job, repeats, text_len, start, count, same_fid
        )
        z_path = os.path.join(build_dir, f"flow_zig_task_{job:03d}.zig")
        with open(z_path, "w", encoding="utf-8") as f:
            f.write(z_src)
        compiled_scripts["zig"].append(z_path)

    # Go module layout: kmpflow/kmp500pkg package compiled once, linked by tasks.
    go_module = os.path.join(build_dir, "gomod")
    go_pkg_dir = os.path.join(go_module, "kmp500pkg")
    os.makedirs(go_pkg_dir, exist_ok=True)
    with open(os.path.join(go_module, "go.mod"), "w", encoding="utf-8") as f:
        f.write("module kmpflow\n\ngo 1.22\n")
    pkg_src = open(files["go_pkg"], "r", encoding="utf-8").read()
    pkg_src = pkg_src.replace("package main", "package kmp500pkg", 1)
    pkg_src = pkg_src.replace("var kmp500Funcs", "var Funcs", 1)
    with open(
        os.path.join(go_pkg_dir, "kmp500pkg.go"), "w", encoding="utf-8"
    ) as f:
        f.write(pkg_src)
    for src_path in compiled_scripts["go"]:
        # Move Go task source into module root so import kmpflow/kmp500pkg works.
        dst = os.path.join(go_module, os.path.basename(src_path))
        shutil.move(src_path, dst)
    compiled_scripts["go"] = [
        os.path.join(go_module, os.path.basename(p))
        for p in compiled_scripts["go"]
    ]
    return compiled_scripts, go_module, os.path.join(build_dir, "gocache")


def summarize_flow(
    wall,
    tracker,
    proc_stats,
    task_results,
    extra,
    runtimes,
):
    peak_bytes, avg_conc_bytes, _samples = tracker.stop()
    total_cpu = sum(x["cpu_s"] for x in proc_stats)
    total_mem = sum(x["max_rss_bytes"] for x in proc_stats)
    max_proc_cpu = max((x["cpu_s"] for x in proc_stats), default=0.0)
    max_proc_rss = max((x["max_rss_bytes"] for x in proc_stats), default=0)
    max_task_cpu = max((t["cpu_s"] for t in task_results), default=0.0)
    return {
        "flow_wall_s": wall,
        "total_cpu_s": total_cpu,
        "avg_cpu_per_task_s": total_cpu / runtimes,
        "max_task_cpu_s": max_task_cpu,
        "max_process_cpu_s": max_proc_cpu,
        "peak_conc_mem_bytes": peak_bytes,
        "avg_conc_mem_bytes": avg_conc_bytes,
        "total_mem_sum_bytes": total_mem,
        "avg_mem_per_task_bytes": total_mem / runtimes,
        "max_process_rss_bytes": max_proc_rss,
        "extras": extra,
    }


def run_compiled_flow(
    kind,
    label,
    functions,
    runtimes,
    partitions,
    repeats,
    text_len,
    files,
    compiled_scripts,
    go_module,
    gocache,
    cc,
    expected,
):
    tracker = MemoryTracker()
    t0 = time.perf_counter()
    tracker.start()
    proc_stats = []
    extra = {}
    task_results = []
    bins = []

    # 1) Build package once as a reusable library / object.
    if kind == "c":
        pkg_obj = os.path.join(os.path.dirname(files["c_pkg"]), "kmp500_pkg.o")
        pb = run_tracked(
            [cc, "-O3", "-c", files["c_pkg"], "-o", pkg_obj], tracker
        )
        proc_stats.append(pb)
        extra["package_build"] = pb
        for job, script in enumerate(compiled_scripts["c"]):
            out = os.path.join(
                os.path.dirname(script), f"flow_c_bin_{job:03d}"
            )
            bins.append(out)
            cmd = [cc, "-O3", "-o", out, script, pkg_obj]
            task_results.append((job, cmd, out))
    elif kind == "rust":
        rlib = os.path.join(os.path.dirname(files["rust_pkg"]), "libkmp500_pkg.rlib")
        pb = run_tracked(
            [
                "rustc",
                "--crate-type=rlib",
                "--crate-name=kmp500_pkg",
                "-O",
                "-o",
                rlib,
                files["rust_pkg"],
            ],
            tracker,
        )
        proc_stats.append(pb)
        extra["package_build"] = pb
        for job, script in enumerate(compiled_scripts["rust"]):
            out = os.path.join(
                os.path.dirname(script), f"flow_rust_bin_{job:03d}"
            )
            bins.append(out)
            cmd = [
                "rustc",
                "-O",
                "--extern",
                f"kmp500_pkg={rlib}",
                "-o",
                out,
                script,
            ]
            task_results.append((job, cmd, out))
    elif kind == "go":
        go_env = os.environ.copy()
        go_env["GOCACHE"] = gocache
        os.makedirs(gocache, exist_ok=True)
        pb = run_tracked(
            ["go", "build", "./kmp500pkg"], tracker, cwd=go_module, env=go_env
        )
        proc_stats.append(pb)
        extra["package_build"] = pb
        for job, script in enumerate(compiled_scripts["go"]):
            out = os.path.join(go_module, f"flow_go_bin_{job:03d}")
            bins.append(out)
            cmd = ["go", "build", "-o", out, os.path.basename(script)]
            task_results.append((job, cmd, out))
    elif kind == "zig":
        zig_lib = os.path.join(
            os.path.dirname(files["zig_pkg"]), "libkmp500_pkg.a"
        )
        pb = run_tracked(
            [
                "zig",
                "build-lib",
                "-OReleaseFast",
                "-static",
                f"-femit-bin={zig_lib}",
                files["zig_pkg"],
            ],
            tracker,
        )
        proc_stats.append(pb)
        extra["package_build"] = pb
        for job, script in enumerate(compiled_scripts["zig"]):
            out = os.path.join(
                os.path.dirname(script), f"flow_zig_bin_{job:03d}"
            )
            bins.append(out)
            cmd = [
                "zig",
                "build-exe",
                "-OReleaseFast",
                f"-femit-bin={out}",
                script,
                zig_lib,
                "-lc",
            ]
            task_results.append((job, cmd, out))
    else:
        raise ValueError(kind)

    # 2) 30 parallel compile+link -> run pipelines.
    def one_task(job, compile_cmd, binary):
        cst = run_tracked(
            compile_cmd,
            tracker,
            cwd=go_module if kind == "go" else ROOT,
            env=go_env if kind == "go" else None,
        )
        rst = run_tracked(
            [binary],
            tracker,
            capture_stdout=True,
        )
        return {
            "job": job,
            "output": rst["stdout"],
            "compile": cst,
            "run": rst,
            "cpu_s": cst["cpu_s"] + rst["cpu_s"],
            "mem_sum_bytes": cst["max_rss_bytes"] + rst["max_rss_bytes"],
        }

    results = {}
    with ThreadPoolExecutor(max_workers=runtimes) as pool:
        futs = [
            pool.submit(one_task, job, cmd, out)
            for job, cmd, out in task_results
        ]
        for fut in futs:
            r = fut.result()
            results[r["job"]] = r
            proc_stats.append(r["compile"])
            proc_stats.append(r["run"])
    task_results = [results[j] for j in range(runtimes)]
    outputs = {j: task_results[j]["output"] for j in range(runtimes)}
    if expected is None:
        for job, out in outputs.items():
            if not out.startswith(f"{job} "):
                raise RuntimeError(f"{label}: bad output for job {job}: {out!r}")
    else:
        for job, out in outputs.items():
            if out != expected[job]:
                raise RuntimeError(
                    f"{label}: job {job} output mismatch: {out!r} != {expected[job]!r}"
                )
    wall = time.perf_counter() - t0
    res = summarize_flow(
        wall, tracker, proc_stats, task_results, extra, runtimes
    )
    pb = extra.get("package_build", {})
    task_compile = [t["compile"] for t in task_results]
    task_run = [t["run"] for t in task_results]
    pkg_cpu = pb.get("cpu_s", 0.0)
    pkg_rss = pb.get("max_rss_bytes", 0)
    tcomp_cpu = sum(x["cpu_s"] for x in task_compile)
    trun_cpu = sum(x["cpu_s"] for x in task_run)
    tcomp_rss = [x["max_rss_bytes"] for x in task_compile]
    trun_rss = [x["max_rss_bytes"] for x in task_run]
    res["compile_run_breakdown"] = {
        "package_build_cpu_s": pkg_cpu,
        "package_build_rss_mib": pkg_rss / 1048576.0,
        "task_compile_cpu_s": tcomp_cpu,
        "task_compile_cpu_avg_s": tcomp_cpu / runtimes,
        "task_compile_rss_sum_mib": sum(tcomp_rss) / 1048576.0,
        "task_compile_rss_avg_mib": (sum(tcomp_rss) / runtimes) / 1048576.0,
        "task_compile_rss_max_mib": (max(tcomp_rss) if tcomp_rss else 0) / 1048576.0,
        "compile_cpu_total_s": pkg_cpu + tcomp_cpu,
        "compile_rss_sum_mib": (pkg_rss + sum(tcomp_rss)) / 1048576.0,
        "compile_process_rss_max_mib": max([pkg_rss] + tcomp_rss) / 1048576.0,
        "run_cpu_s": trun_cpu,
        "run_cpu_avg_s": trun_cpu / runtimes,
        "run_rss_sum_mib": sum(trun_rss) / 1048576.0,
        "run_rss_avg_mib": (sum(trun_rss) / runtimes) / 1048576.0,
        "run_process_rss_max_mib": (max(trun_rss) if trun_rss else 0) / 1048576.0,
    }

    # 3) Pure run-only phase: execute the 30 already-built binaries concurrently
    # with no compiler processes active. This separates runtime-only CPU/memory
    # from the compile+run flow metrics measured above.
    class _NoopTracker:
        def add(self, pid):
            pass

        def remove(self, pid):
            pass

    run_only_tracker = _NoopTracker()
    run_only_t0 = time.perf_counter()
    run_only_proc_stats = []
    run_only_results = []

    def one_run_only(job, binary):
        st = run_tracked([binary], run_only_tracker, capture_stdout=True)
        return {"job": job, "output": st["stdout"], "run": st}

    with ThreadPoolExecutor(max_workers=runtimes) as pool:
        futs = [
            pool.submit(one_run_only, job, binary)
            for job, binary in enumerate(bins)
        ]
        for fut in futs:
            r = fut.result()
            run_only_results.append(r)
            run_only_proc_stats.append(r["run"])
    run_only_results.sort(key=lambda r: r["job"])
    run_only_outputs = {r["job"]: r["output"] for r in run_only_results}
    if expected is None:
        for job, out in run_only_outputs.items():
            if not out.startswith(f"{job} "):
                raise RuntimeError(
                    f"{label} run-only: bad output for job {job}: {out!r}"
                )
    else:
        for job, out in run_only_outputs.items():
            if out != expected[job]:
                raise RuntimeError(
                    f"{label} run-only: job {job} output mismatch: "
                    f"{out!r} != {expected[job]!r}"
                )
    run_only_wall = time.perf_counter() - run_only_t0
    run_only_cpu = sum(x["cpu_s"] for x in run_only_proc_stats)
    run_only_mem = sum(x["max_rss_bytes"] for x in run_only_proc_stats)
    run_only_maxrss = max(
        (x["max_rss_bytes"] for x in run_only_proc_stats), default=0
    )
    res["run_only"] = {
        "wall_s": run_only_wall,
        "cpu_s": run_only_cpu,
        "cpu_avg_per_task_s": run_only_cpu / runtimes,
        "total_mem_sum_bytes": run_only_mem,
        "avg_mem_per_task_bytes": run_only_mem / runtimes,
        "max_process_rss_bytes": run_only_maxrss,
    }
    res["compile_run_breakdown"].update(
        {
            "run_only_wall_s": run_only_wall,
            "run_only_cpu_s": run_only_cpu,
            "run_only_cpu_avg_s": run_only_cpu / runtimes,
            "run_only_rss_sum_mib": run_only_mem / 1048576.0,
            "run_only_rss_avg_mib": (run_only_mem / runtimes) / 1048576.0,
            "run_only_max_process_rss_mib": run_only_maxrss / 1048576.0,
            "compile_plus_run_cpu_s": res["total_cpu_s"],
            "compile_plus_run_wall_s": res["flow_wall_s"],
            "compile_plus_run_rss_sum_mib": res["total_mem_sum_bytes"] / 1048576.0,
            "compile_plus_run_peak_conc_mem_mib": (
                res["peak_conc_mem_bytes"] / 1048576.0
            ),
            "compile_plus_run_avg_conc_mem_mib": (
                res["avg_conc_mem_bytes"] / 1048576.0
            ),
            "compile_plus_run_max_process_rss_mib": (
                res["max_process_rss_bytes"] / 1048576.0
            ),
        }
    )
    res["outputs"] = outputs
    return res


def run_interpreted_flow(
    kind,
    label,
    runtimes,
    partitions,
    repeats,
    text_len,
    per,
    files,
    expected,
    tj_env,
    same_fid=-1,
):
    tracker = MemoryTracker()
    t0 = time.perf_counter()
    tracker.start()
    proc_stats = []
    task_results = []
    extra = {}
    daemon = None
    daemon_sock = None
    daemon_dir = None
    cache_stats = None

    if kind == "tinyjit-cache":
        daemon, daemon_sock, daemon_dir = base.start_cache_daemon(
            64 * 1024 * 1024, tj_env
        )
        tracker.add(daemon.pid)

    py = shutil.which("python3") or sys.executable
    args_base = [
        str(repeats),
        str(text_len),
        str(per),
    ]
    py_env = os.environ.copy()
    py_env["PYTHONDONTWRITEBYTECODE"] = "1"

    def build_cmd(job, start, count):
        a = [str(job)] + args_base + [str(start), str(count), str(same_fid)]
        if kind == "python":
            return ([py, files["python_worker"]] + a), None, py_env
        if kind == "bun":
            return (["bun", files["js_worker"]] + a), None, None
        if kind == "node":
            return (["node", files["js_worker"]] + a), None, None
        if kind == "lua":
            return (["lua", files["lua_worker"]] + a), None, None
        if kind == "luajit":
            return (["luajit", files["luajit_worker"]] + a), None, None
        if kind == "tinyjit":
            cmd = [TJ, "--jit-threshold", "4", files["tinyjit_worker"]]
            for v in a:
                cmd.extend(["--arg", v])
            return cmd, None, tj_env
        if kind == "tinyjit-cache":
            cmd = [
                TJ,
                "--cache-socket",
                daemon_sock,
                "--jit-threshold",
                "4",
                files["tinyjit_worker"],
            ]
            for v in a:
                cmd.extend(["--arg", v])
            return cmd, None, tj_env
        raise ValueError(kind)

    def one_task(job, start, count):
        cmd, cwd, env = build_cmd(job, start, count)
        st = run_tracked(
            cmd, tracker, cwd=cwd or ROOT, env=env, capture_stdout=True
        )
        return {
            "job": job,
            "output": st["stdout"],
            "cpu_s": st["cpu_s"],
            "mem_sum_bytes": st["max_rss_bytes"],
            "run": st,
        }

    results = {}
    with ThreadPoolExecutor(max_workers=runtimes) as pool:
        futs = [
            pool.submit(one_task, job, start, count)
            for job, (start, count) in enumerate(partitions)
        ]
        for fut in futs:
            r = fut.result()
            results[r["job"]] = r
            proc_stats.append(r["run"])
    task_results = [results[j] for j in range(runtimes)]
    outputs = {j: task_results[j]["output"] for j in range(runtimes)}
    for job, out in outputs.items():
        if out != expected[job]:
            raise RuntimeError(
                f"{label}: job {job} output mismatch: {out!r} != {expected[job]!r}"
            )

    if kind == "tinyjit-cache":
        stats_p = base.run(
            [TJ, "--cache-stats", daemon_sock], env=tj_env, timeout=30
        )
        if stats_p.returncode != 0:
            raise RuntimeError(f"cache stats failed: {stats_p.stderr}")
        cache_stats = json.loads(stats_p.stdout)
        if (
            cache_stats.get("misses") != 1
            or cache_stats.get("compiles") != 1
            or cache_stats.get("hits") != max(0, runtimes - 1)
            or cache_stats.get("entries") != 1
        ):
            raise RuntimeError(
                "module shared cache was not used as expected: "
                f"{cache_stats} want misses=1 compiles=1 "
                f"hits={max(0, runtimes - 1)} entries=1"
            )
        if (
            cache_stats.get("jit_puts", 0) <= 0
            or cache_stats.get("jit_entries", 0) <= 0
            or cache_stats.get("jit_bytes", 0) <= 0
        ):
            raise RuntimeError(
                "shared JIT code cache was not populated: "
                f"{cache_stats}"
            )
        daemon.terminate()
        ru, _status = base.reap_child(daemon, timeout=10.0)
        tracker.remove(daemon.pid)
        d_cpu = (ru.ru_utime + ru.ru_stime) if ru is not None else 0.0
        d_rss = base.maxrss_bytes(ru) if ru is not None else 0
        proc_stats.append(
            {
                "wall_s": 0.0,
                "cpu_s": d_cpu,
                "cpu_user_s": ru.ru_utime if ru else 0.0,
                "cpu_sys_s": ru.ru_stime if ru else 0.0,
                "max_rss_bytes": d_rss,
                "stdout": "",
            }
        )
        extra["daemon_cpu_s"] = d_cpu
        extra["daemon_rss_bytes"] = d_rss
        extra["cache_stats"] = cache_stats
        shutil.rmtree(daemon_dir, ignore_errors=True)

    wall = time.perf_counter() - t0
    res = summarize_flow(wall, tracker, proc_stats, task_results, extra, runtimes)
    res["outputs"] = outputs
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--functions", type=int, default=5000)
    ap.add_argument("--runtimes", type=int, default=30)
    ap.add_argument("--per-runtime", type=int, default=167)
    ap.add_argument("--repeats", type=int, default=1)
    ap.add_argument("--text-len", type=int, default=4096)
    ap.add_argument(
        "--workload",
        choices=("same-function", "exact-partition"),
        default="same-function",
        help="same-function: every client calls kmp_000 with its own input; "
        "exact-partition: disjoint function slices per client",
    )
    ap.add_argument(
        "--raw-kmp",
        action="store_true",
        help="TinyJIT KMP package uses raw_slice<u8>/raw_slice<int> "
        "(non-GC raw memory) instead of byte_array/int_array",
    )
    ap.add_argument(
        "--languages",
        default="all",
        help="comma list: c,rust,go,zig,python,bun,node,lua,luajit,tinyjit,tinyjit-cache",
    )
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()
    if args.functions < 1 or args.runtimes < 1 or args.repeats < 1 or args.text_len < 1:
        ap.error("functions/runtimes/repeats/text-len must be positive")
    if args.languages == "all":
        selected = [k for k, _ in TARGETS]
    else:
        selected = [x.strip() for x in args.languages.split(",") if x.strip()]
        known = {k for k, _ in TARGETS}
        bad = [x for x in selected if x not in known]
        if bad:
            ap.error(f"unknown language(s): {', '.join(bad)}")
    if "c" not in selected:
        # C is used for reference outputs; run it first silently as reference.
        selected = ["c"] + selected
    labels = dict(TARGETS)

    partitions = []
    for job in range(args.runtimes):
        start = (job * args.functions) // args.runtimes
        end = ((job + 1) * args.functions) // args.runtimes
        partitions.append((start, end - start))
    covered = {
        (start + k) % args.functions
        for start, count in partitions
        for k in range(count)
    }

    build_dir = tempfile.mkdtemp(prefix="tj-kmp5000-flow-")
    try:
        files = base.generate_packages(
            build_dir,
            args.functions,
            tinyjit_raw_kmp=args.raw_kmp,
            same_function=(args.workload == "same-function"),
        )
        same_fid = 0 if args.workload == "same-function" else None
        compiled_scripts, go_module, gocache = generate_flow_artifacts(
            files,
            build_dir,
            args.functions,
            partitions,
            args.repeats,
            args.text_len,
            same_fid,
        )
        cc = os.environ.get(
            "CC", "clang" if shutil.which("clang") else "cc"
        )
        tj_env = os.environ.copy()
        old_tj = tj_env.get("TJ_PATH", "")
        tj_pkg_dir = os.path.dirname(files["tinyjit_pkg"])
        tj_env["TJ_PATH"] = tj_pkg_dir + ((":" + old_tj) if old_tj else "")

        expected = None
        summary = {}
        coverage = (
            f"{len(covered)}/{args.functions}"
            if same_fid is None
            else f"1/{args.functions} (same fid={same_fid})"
        )
        print(
            f"KMP-5000 whole-flow benchmark: functions={args.functions} "
            f"runtimes={args.runtimes} coverage={coverage} "
            f"repeats={args.repeats} text_len={args.text_len} "
            f"workload={args.workload} raw_kmp={args.raw_kmp} "
            f"host={base.platform.machine()} cpus={os.cpu_count()}"
        )
        for kind in selected:
            label = labels[kind]
            print(f"\n=== flow: {label} ===", flush=True)
            if kind in ("c", "rust", "go", "zig"):
                if kind == "rust" and not shutil.which("rustc"):
                    print("skip rust: rustc missing", file=sys.stderr)
                    continue
                if kind == "go" and not shutil.which("go"):
                    print("skip go: go missing", file=sys.stderr)
                    continue
                if kind == "zig" and not shutil.which("zig"):
                    print("skip zig: zig missing", file=sys.stderr)
                    continue
                res = run_compiled_flow(
                    kind,
                    label,
                    args.functions,
                    args.runtimes,
                    partitions,
                    args.repeats,
                    args.text_len,
                    files,
                    compiled_scripts,
                    go_module,
                    gocache,
                    cc,
                    expected if kind != "c" else None,
                )
            else:
                res = run_interpreted_flow(
                    kind,
                    label,
                    args.runtimes,
                    partitions,
                    args.repeats,
                    args.text_len,
                    args.per_runtime,
                    files,
                    expected,
                    tj_env,
                    same_fid=0 if same_fid is not None else -1,
                )
            if kind == "c":
                expected = res["outputs"]
            summary[kind] = res
            print(
                f"  flow wall={res['flow_wall_s']:.3f}s "
                f"CPU total={res['total_cpu_s']:.3f}s "
                f"avg/task={res['avg_cpu_per_task_s']:.3f}s "
                f"max_task={res['max_task_cpu_s']:.3f}s "
                f"peakMem={res['peak_conc_mem_bytes'] / 1048576:.1f}MB "
                f"avgConcMem={res['avg_conc_mem_bytes'] / 1048576:.1f}MB "
                f"totalMem={res['total_mem_sum_bytes'] / 1048576:.1f}MB",
                flush=True,
            )
            ro = res.get("run_only")
            if ro:
                print(
                    f"  run-only: wall={ro['wall_s']:.3f}s "
                    f"CPU={ro['cpu_s']:.3f}s "
                    f"totalMem={ro['total_mem_sum_bytes'] / 1048576:.2f}MB "
                    f"maxProcM={ro['max_process_rss_bytes'] / 1048576:.2f}MB",
                    flush=True,
                )

        print(
            "\n=== Whole-flow summary (package build/compile + 30 parallel compile/run) ==="
        )
        header = (
            f"{'implementation':<26} {'wall_s':>7} {'CPU_tot':>8} "
            f"{'CPU_avg':>8} {'CPU_maxT':>8} {'CPU_maxP':>8} "
            f"{'peakMem':>9} {'avgConcM':>9} {'totMem':>10} "
            f"{'avgM/task':>9} {'maxProcM':>9}"
        )
        print(header)
        print("-" * len(header))
        for kind in selected:
            if kind not in summary:
                continue
            r = summary[kind]
            label = labels[kind]
            print(
                f"{label:<26} {r['flow_wall_s']:7.3f} "
                f"{r['total_cpu_s']:8.3f} {r['avg_cpu_per_task_s']:8.3f} "
                f"{r['max_task_cpu_s']:8.3f} {r['max_process_cpu_s']:8.3f} "
                f"{r['peak_conc_mem_bytes'] / 1048576:9.2f} "
                f"{r['avg_conc_mem_bytes'] / 1048576:9.2f} "
                f"{r['total_mem_sum_bytes'] / 1048576:10.2f} "
                f"{r['avg_mem_per_task_bytes'] / 1048576:9.2f} "
                f"{r['max_process_rss_bytes'] / 1048576:9.2f}"
            )

        if "tinyjit-cache" in summary:
            ex = summary["tinyjit-cache"]["extras"]
            cs = ex.get("cache_stats", {})
            print(
                "\nTinyJIT shared cache: "
                f"misses={cs.get('misses')} hits={cs.get('hits')} "
                f"compiles={cs.get('compiles')} bytes={cs.get('bytes')} "
                f"daemon CPU={ex.get('daemon_cpu_s', 0):.3f}s "
                f"daemon RSS={ex.get('daemon_rss_bytes', 0) / 1048576:.2f}MB"
            )
            print(
                "  JIT code cache: "
                f"hits={cs.get('jit_hits', 0)} "
                f"misses={cs.get('jit_misses', 0)} "
                f"puts={cs.get('jit_puts', 0)} "
                f"evictions={cs.get('jit_evictions', 0)} "
                f"entries={cs.get('jit_entries', 0)} "
                f"bytes={cs.get('jit_bytes', 0)} "
                f"max_bytes={cs.get('jit_max_bytes', 0)}"
            )
        print(
            "\nMetrics: CPU_tot = all package-build + task-compile + task-run "
            "+ daemon CPU; CPU_avg = CPU_tot/30; CPU_maxT = max task "
            "(compile+run) CPU; CPU_maxP = max single process CPU; "
            "peakMem = max concurrent sampled sum RSS; avgConcM = time-weighted "
            "average sampled sum RSS; totMem = sum per-process max RSS; "
            "avgM/task = totMem/30; maxProcM = max single process RSS."
        )
        print(
            "For C/Rust/Go/Zig the full 5000-function package is built once as "
            "object/rlib/cached package library; 30 distinct task scripts are "
            "then compiled+linked+run in parallel (each binary contains all "
            "5000 functions)."
        )

        if args.json_out:
            clean = {}
            for k, r in summary.items():
                clean[k] = {kk: vv for kk, vv in r.items() if kk != "outputs"}
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump(
                    {"config": vars(args), "summary": clean},
                    f,
                    indent=2,
                )
    finally:
        shutil.rmtree(build_dir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
