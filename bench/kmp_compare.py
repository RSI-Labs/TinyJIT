#!/usr/bin/env python3
"""KMP benchmark: 100 concurrent jobs on shared TinyJIT cache vs standalone ports.

Every job id 0..jobs-1 deterministically builds the same text/pattern and runs
the KMP scan for the same number of repeats across all implementations.  The
shared TinyJIT target starts one Phase 2 `--cache-daemon`; all 100 `tj
--cache-socket` workers fetch/mmap the same compiled KMP artifact (kmp package
included), so the daemon reports one miss/compile and jobs-1 shared hits.

Metrics:
  * wall: makespan from spawning all jobs until all are reaped (seconds)
  * total CPU: sum of process user+sys CPU time (seconds), including daemon
  * sum peak RSS: sum of per-process ru_maxrss (MB, upper bound; shared pages
    are counted once per process)
  * max peak RSS / median peak RSS per process (MB)
"""

import argparse
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")
PORTS = os.path.join(ROOT, "bench", "kmp_ports")
WORKER = os.path.join(ROOT, "bench", "kmp.tj")

TARGETS = [
    ("c", "C (cc -O3)"),
    ("rust", "Rust (rustc -O)"),
    ("go", "Go"),
    ("python", "Python 3"),
    ("bun", "Bun"),
    ("node", "Node.js"),
    ("lua", "Lua 5.4"),
    ("luajit", "LuaJIT 2.1"),
    ("tinyjit", "TinyJIT standalone"),
    ("tinyjit-cache", "TinyJIT shared cache"),
]


def run(cmd, timeout=600, **kw):
    return subprocess.run(
        cmd,
        cwd=ROOT,
        text=True,
        capture_output=True,
        timeout=timeout,
        **kw,
    )


def build(cmd):
    p = run(cmd, timeout=300)
    if p.returncode != 0:
        raise RuntimeError(
            f"build failed: {' '.join(cmd)}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}"
        )


def maxrss_bytes(ru):
    # macOS reports bytes; Linux reports kilobytes.
    if sys.platform == "darwin":
        return int(ru.ru_maxrss)
    return int(ru.ru_maxrss) * 1024


def reap_child(proc, timeout=10.0):
    """Wait for a Popen child with os.wait4 and return (rusage, status)."""
    deadline = time.perf_counter() + timeout
    while True:
        try:
            pid, status, ru = os.wait4(proc.pid, os.WNOHANG)
        except ChildProcessError:
            pid, status, ru = proc.pid, 0, None
        if pid != 0:
            proc.returncode = os.waitstatus_to_exitcode(status)
            if ru is None:
                return None, status
            return ru, status
        if time.perf_counter() >= deadline:
            proc.kill()
            _, status, ru = os.wait4(proc.pid, 0)
            proc.returncode = os.waitstatus_to_exitcode(status)
            return ru, status
        time.sleep(0.01)


def concurrent_run(commands, expected, label):
    procs = []
    t0 = time.perf_counter()
    for job, cmd in commands:
        p = subprocess.Popen(
            cmd,
            cwd=ROOT,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        procs.append((job, p, cmd))
    wall = None
    cpu_user = 0.0
    cpu_sys = 0.0
    rss_list = []
    for job, p, cmd in procs:
        ru, status = reap_child(p, timeout=180.0)
        code = os.waitstatus_to_exitcode(status)
        data = p.stdout.read() if p.stdout else b""
        if p.stdout:
            p.stdout.close()
        p.returncode = code
        if code != 0:
            diag = run(cmd, timeout=60)
            raise RuntimeError(
                f"{label}: job {job} exited {code}\n"
                f"stdout:\n{diag.stdout}\nstderr:\n{diag.stderr}"
            )
        out = data.decode("utf-8", "replace").strip()
        if expected is not None and out != expected[job]:
            raise RuntimeError(
                f"{label}: job {job} output mismatch: got {out!r}, "
                f"expected {expected[job]!r}"
            )
        if ru is not None:
            cpu_user += ru.ru_utime
            cpu_sys += ru.ru_stime
            rss_list.append(maxrss_bytes(ru))
    wall = time.perf_counter() - t0
    return {
        "wall_s": wall,
        "cpu_user_s": cpu_user,
        "cpu_sys_s": cpu_sys,
        "cpu_s": cpu_user + cpu_sys,
        "rss_list": rss_list,
        "rss_sum_bytes": sum(rss_list),
        "rss_max_bytes": max(rss_list) if rss_list else 0,
        "rss_median_bytes": statistics.median(rss_list) if rss_list else 0,
    }


def start_cache_daemon(cache_max):
    sock_dir = tempfile.mkdtemp(prefix="tj-kmp-cache-")
    sock = os.path.join(sock_dir, "cache.sock")
    proc = subprocess.Popen(
        [
            TJ,
            "--cache-daemon",
            sock,
            "--cache-max-bytes",
            str(cache_max),
        ],
        cwd=ROOT,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    deadline = time.perf_counter() + 5.0
    while time.perf_counter() < deadline:
        if os.path.exists(sock):
            return proc, sock, sock_dir
        if proc.poll() is not None:
            raise RuntimeError("cache daemon exited before creating socket")
        time.sleep(0.01)
    proc.kill()
    raise RuntimeError("cache daemon socket did not appear")


def stop_cache_daemon(proc, sock_dir):
    proc.terminate()
    ru, status = reap_child(proc, timeout=10.0)
    try:
        shutil.rmtree(sock_dir, ignore_errors=True)
    except Exception:
        pass
    return ru, status


def build_ports(selected, build_dir):
    bins = {}
    cc = os.environ.get("CC", "clang" if shutil.which("clang") else "cc")
    if shutil.which(cc) is None:
        raise RuntimeError(f"C compiler not found: {cc}")
    bins["c"] = os.path.join(build_dir, "kmp_c")
    build([cc, "-O3", "-o", bins["c"], os.path.join(PORTS, "kmp.c")])

    if "rust" in selected:
        if shutil.which("rustc"):
            bins["rust"] = os.path.join(build_dir, "kmp_rust")
            build(["rustc", "-O", "-o", bins["rust"], os.path.join(PORTS, "kmp.rs")])
        else:
            print("skip rust: rustc not found", file=sys.stderr)
    if "go" in selected:
        if shutil.which("go"):
            bins["go"] = os.path.join(build_dir, "kmp_go")
            build(["go", "build", "-o", bins["go"], os.path.join(PORTS, "kmp.go")])
        else:
            print("skip go: go not found", file=sys.stderr)
    return bins


def target_commands(
    kind,
    jobs,
    repeats,
    text_len,
    bins,
    cache_socket=None,
):
    py = shutil.which("python3") or sys.executable
    cmds = []
    for job in range(jobs):
        j = str(job)
        r = str(repeats)
        n = str(text_len)
        if kind == "c":
            cmd = [bins["c"], j, r, n]
        elif kind == "rust":
            cmd = [bins["rust"], j, r, n]
        elif kind == "go":
            cmd = [bins["go"], j, r, n]
        elif kind == "python":
            cmd = [py, os.path.join(PORTS, "kmp.py"), j, r, n]
        elif kind == "bun":
            cmd = ["bun", os.path.join(PORTS, "kmp.js"), j, r, n]
        elif kind == "node":
            cmd = ["node", os.path.join(PORTS, "kmp.js"), j, r, n]
        elif kind == "lua":
            cmd = ["lua", os.path.join(PORTS, "kmp.lua"), j, r, n]
        elif kind == "luajit":
            cmd = ["luajit", os.path.join(PORTS, "kmp.lua"), j, r, n]
        elif kind == "tinyjit":
            cmd = [
                TJ,
                "--jit-threshold",
                "4",
                WORKER,
                "--arg",
                j,
                "--arg",
                r,
                "--arg",
                n,
            ]
        elif kind == "tinyjit-cache":
            cmd = [
                TJ,
                "--cache-socket",
                cache_socket,
                "--jit-threshold",
                "4",
                WORKER,
                "--arg",
                j,
                "--arg",
                r,
                "--arg",
                n,
            ]
        else:
            raise ValueError(kind)
        cmds.append((job, cmd))
    return cmds


def ensure_tools(selected):
    checks = {
        "bun": ("bun", "bun"),
        "node": ("node", "node"),
        "python": ("python3", "python3"),
        "lua": ("lua", "lua"),
        "luajit": ("luajit", "luajit"),
    }
    usable = []
    for kind, label in TARGETS:
        if kind not in selected:
            continue
        tool = checks.get(kind)
        if tool and shutil.which(tool[0]) is None:
            print(f"skip {kind}: {tool[0]} not found", file=sys.stderr)
            continue
        if kind == "rust" and shutil.which("rustc") is None:
            print("skip rust: rustc not found", file=sys.stderr)
            continue
        if kind == "go" and shutil.which("go") is None:
            print("skip go: go not found", file=sys.stderr)
            continue
        usable.append((kind, label))
    return usable


def run_target(
    kind,
    label,
    jobs,
    repeats,
    text_len,
    expected,
    bins,
    cache_max,
):
    extra = {}
    if kind == "tinyjit-cache":
        daemon_proc, sock, sock_dir = start_cache_daemon(cache_max)
        try:
            cmds = target_commands(
                kind, jobs, repeats, text_len, bins, cache_socket=sock
            )
            base = concurrent_run(cmds, expected, label)
            stats_p = run(
                [TJ, "--cache-stats", sock],
                timeout=30,
            )
            if stats_p.returncode != 0:
                raise RuntimeError(f"cache-stats failed:\n{stats_p.stderr}")
            cache_stats = json.loads(stats_p.stdout)
            want_misses = 1
            want_hits = max(0, jobs - 1)
            if (
                cache_stats["misses"] != want_misses
                or cache_stats["compiles"] != 1
                or cache_stats["hits"] != want_hits
                or cache_stats["entries"] != 1
            ):
                raise RuntimeError(
                    "shared cache was not used as expected: "
                    f"stats={cache_stats}, want misses={want_misses} "
                    f"hits={want_hits} compiles=1 entries=1"
                )
            sample_p = run(
                [
                    TJ,
                    "--cache-socket",
                    sock,
                    "--json",
                    "--jit-threshold",
                    "4",
                    WORKER,
                    "--arg",
                    "0",
                    "--arg",
                    str(repeats),
                    "--arg",
                    str(text_len),
                ],
                timeout=120,
            )
            if sample_p.returncode != 0:
                raise RuntimeError(f"TinyJIT cache sample failed:\n{sample_p.stderr}")
            out_line = sample_p.stdout.strip()
            if out_line != expected[0]:
                raise RuntimeError(
                    f"TinyJIT cache sample output mismatch: {out_line!r}"
                )
            sample_lines = [
                ln
                for ln in sample_p.stderr.splitlines()
                if ln.strip().startswith("{")
            ]
            runtime = json.loads(sample_lines[-1]) if sample_lines else None
        finally:
            daemon_ru, daemon_status = stop_cache_daemon(daemon_proc, sock_dir)
        daemon_cpu = 0.0
        daemon_rss = 0
        if daemon_ru is not None:
            daemon_cpu = daemon_ru.ru_utime + daemon_ru.ru_stime
            daemon_rss = maxrss_bytes(daemon_ru)
        base["cpu_s"] += daemon_cpu
        base["rss_sum_bytes"] += daemon_rss
        base["rss_max_bytes"] = max(base["rss_max_bytes"], daemon_rss)
        extra = {
            "daemon_cpu_s": daemon_cpu,
            "daemon_rss_bytes": daemon_rss,
            "cache_stats": cache_stats,
            "runtime": runtime,
        }
    else:
        cmds = target_commands(kind, jobs, repeats, text_len, bins)
        base = concurrent_run(cmds, expected, label)
        if kind == "tinyjit":
            sample_p = run(
                [
                    TJ,
                    "--json",
                    "--jit-threshold",
                    "4",
                    WORKER,
                    "--arg",
                    "0",
                    "--arg",
                    str(repeats),
                    "--arg",
                    str(text_len),
                ],
                timeout=120,
            )
            if sample_p.returncode == 0:
                sample_lines = [
                    ln
                    for ln in sample_p.stderr.splitlines()
                    if ln.strip().startswith("{")
                ]
                extra["runtime"] = (
                    json.loads(sample_lines[-1]) if sample_lines else None
                )
    return base, extra


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=100)
    ap.add_argument("--repeats", type=int, default=8)
    ap.add_argument("--text-len", type=int, default=262144)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument(
        "--languages",
        default="all",
        help="comma list: c,rust,go,python,bun,node,lua,luajit,tinyjit,tinyjit-cache",
    )
    ap.add_argument("--cache-max-bytes", type=int, default=64 * 1024 * 1024)
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()
    if args.jobs < 1 or args.repeats < 1 or args.text_len < 1 or args.runs < 1:
        ap.error("jobs/repeats/text-len/runs must be positive")
    if not os.path.exists(TJ):
        raise SystemExit("tj binary not found; run `make` first")

    if args.languages == "all":
        selected = [k for k, _ in TARGETS]
    else:
        selected = [x.strip() for x in args.languages.split(",") if x.strip()]
        known = {k for k, _ in TARGETS}
        bad = [x for x in selected if x not in known]
        if bad:
            ap.error(f"unknown language(s): {', '.join(bad)}")
    usable = ensure_tools(selected)

    build_dir = tempfile.mkdtemp(prefix="tj-kmp-bin-")
    try:
        bins = build_ports(selected, build_dir)
        # Compute authoritative per-job outputs with the C reference.
        expected = {}
        for job in range(args.jobs):
            p = run(
                [
                    bins["c"],
                    str(job),
                    str(args.repeats),
                    str(args.text_len),
                ],
                timeout=60,
            )
            if p.returncode != 0:
                raise RuntimeError(f"C reference failed for job {job}")
            expected[job] = p.stdout.strip()

        print(
            f"KMP benchmark: jobs={args.jobs} repeats={args.repeats} "
            f"text_len={args.text_len} runs={args.runs} "
            f"host={platform.machine()} cpus={os.cpu_count()}"
        )
        results = {kind: [] for kind, _ in usable}
        extras = {kind: [] for kind, _ in usable}
        for run_idx in range(args.runs):
            print(f"\n=== run {run_idx + 1}/{args.runs} ===", flush=True)
            for kind, label in usable:
                res, extra = run_target(
                    kind,
                    label,
                    args.jobs,
                    args.repeats,
                    args.text_len,
                    expected,
                    bins,
                    args.cache_max_bytes,
                )
                results[kind].append(res)
                extras[kind].append(extra)
                print(
                    f"{label:<24} wall {res['wall_s']:7.3f}s "
                    f"cpu {res['cpu_s']:7.3f}s "
                    f"rss_sum {res['rss_sum_bytes'] / 1048576:8.1f}MB "
                    f"rss_max {res['rss_max_bytes'] / 1048576:6.1f}MB",
                    flush=True,
                )
    finally:
        shutil.rmtree(build_dir, ignore_errors=True)

    def med(vals):
        return statistics.median(vals)

    summary = {}
    print("\n=== Summary (median of runs) ===")
    print(
        f"{'implementation':<24} {'wall_s':>8} {'cpu_s':>8} "
        f"{'cpu/job_ms':>10} {'rss_sum_MB':>11} {'rss_max_MB':>11} "
        f"{'rss_med_MB':>10}"
    )
    print("-" * 96)
    for kind, label in usable:
        rs = results[kind]
        wall = med([r["wall_s"] for r in rs])
        cpu = med([r["cpu_s"] for r in rs])
        rss_sum = med([r["rss_sum_bytes"] for r in rs]) / 1048576.0
        rss_max = med([r["rss_max_bytes"] for r in rs]) / 1048576.0
        rss_med = med([r["rss_median_bytes"] for r in rs]) / 1048576.0
        summary[kind] = {
            "label": label,
            "wall_s": wall,
            "cpu_s": cpu,
            "cpu_per_job_ms": cpu * 1000.0 / args.jobs,
            "rss_sum_mb": rss_sum,
            "rss_max_mb": rss_max,
            "rss_median_mb": rss_med,
            "extras": extras[kind],
        }
        print(
            f"{label:<24} {wall:8.3f} {cpu:8.3f} "
            f"{cpu * 1000.0 / args.jobs:10.2f} {rss_sum:11.2f} "
            f"{rss_max:11.2f} {rss_med:10.2f}"
        )

    if "tinyjit-cache" in summary:
        st = summary["tinyjit-cache"]["extras"][0]
        cs = st.get("cache_stats") or {}
        print("\nTinyJIT shared cache daemon:")
        print(
            f"  artifact cache: misses={cs.get('misses')} hits={cs.get('hits')} "
            f"compiles={cs.get('compiles')} entries={cs.get('entries')} "
            f"bytes={cs.get('bytes')} (entries=1 => one shared KMP blob)"
        )
        print(
            f"  daemon CPU={st.get('daemon_cpu_s', 0):.3f}s "
            f"RSS={st.get('daemon_rss_bytes', 0) / 1048576:.2f} MB"
        )
        rt = st.get("runtime")
        if rt:
            print(
                "  sample runtime (one worker): "
                f"program={rt['program']['used_bytes']}B "
                f"heap={rt['heap']['capacity_bytes']}B "
                f"stack={rt['stack']['capacity_bytes']}B "
                f"jit_map={rt['jit']['mapped_bytes']}B "
                f"tracked={rt['totals']['tracked_allocation_bytes']}B"
            )

    # Highlight the requested TinyJIT shared cache vs 100 C CLI comparison.
    if "c" in summary and "tinyjit-cache" in summary:
        c = summary["c"]
        t = summary["tinyjit-cache"]
        print(f"\nTinyJIT shared cache vs C ({args.jobs} CLI jobs):")
        print(
            f"  wall  : TinyJIT {t['wall_s']:.3f}s vs C {c['wall_s']:.3f}s "
            f"({t['wall_s'] / c['wall_s']:.2f}x)"
        )
        print(
            f"  CPU   : TinyJIT {t['cpu_s']:.3f}s vs C {c['cpu_s']:.3f}s "
            f"({t['cpu_s'] / c['cpu_s']:.2f}x)"
        )
        print(
            f"  RSSsum: TinyJIT {t['rss_sum_mb']:.1f}MB vs C {c['rss_sum_mb']:.1f}MB "
            f"({t['rss_sum_mb'] / c['rss_sum_mb']:.2f}x; shared pages counted per process)"
        )

    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(
                {
                    "config": vars(args),
                    "summary": summary,
                    "all_runs": results,
                },
                f,
                indent=2,
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())
