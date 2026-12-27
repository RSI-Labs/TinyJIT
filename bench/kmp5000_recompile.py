#!/usr/bin/env python3
"""KMP-5000 C/Rust/Go per-script recompilation benchmark.

For each of the 30 concurrent runtime jobs, generate a distinct worker script
with different baked-in input constants (job id, partition, repeats, text
length), compile package + script into a distinct binary, measure all 30
compilations (wall makespan, summed CPU, summed compiler peak RSS), then run
the 30 binaries concurrently and measure 30-run CPU and peak RSS sum.
"""

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kmp500_compare as base

ROOT = base.ROOT
TJ = base.TJ


def c_script_source(functions, job, repeats, text_len, start, count,
                    same_fid=None):
    fid_line = (
        f"int fid = {same_fid};"
        if same_fid is not None
        else f"int fid = (int)(((long long)start + k) % {functions}LL);"
    )
    start_line = (
        "" if same_fid is not None else f"  const int start = {start};\n"
    )
    return f"""#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
typedef int (*Kmp500Fn)(const unsigned char *, int, const unsigned char *, int);
extern const Kmp500Fn kmp500_funcs[{functions}];
static unsigned int next_byte(unsigned long long *state) {{
  *state = (*state * 37ULL + 17ULL) % 1000003ULL;
  return 97u + (unsigned int)(*state % 4ULL);
}}
int main(void) {{
  const int job = {job};
  const int repeats = {repeats};
  const int n = {text_len};
{start_line.rstrip()}
  const int count = {count};
  const int m = 16 + (job % 33);
  unsigned char *pat = malloc((size_t)m);
  unsigned char *text = malloc((size_t)(n > 0 ? n : 1));
  if (!pat || !text) return 2;
  unsigned long long pstate =
      1ULL + (unsigned long long)(((long long)job * 104729LL + 12345LL) % 1000002LL);
  for (int j = 0; j < m; j++) pat[j] = (unsigned char)next_byte(&pstate);
  unsigned long long state =
      1ULL + (unsigned long long)(((long long)job * 7919LL + 777LL) % 1000002LL);
  int i = 0;
  while (i < n) {{
    int f = 0;
    while (f < 97 && i < n) {{ text[i++] = (unsigned char)next_byte(&state); f++; }}
    int j = 0;
    while (j < m && i < n) text[i++] = pat[j++];
  }}
  long long total = 0;
  for (int r = 0; r < repeats; r++) {{
    for (int k = 0; k < count; k++) {{
      {fid_line}
      total += kmp500_funcs[fid](text, n, pat, m);
    }}
  }}
  printf("%d %lld\\n", job, total);
  free(text);
  free(pat);
  return 0;
}}
"""


def rust_script_source(functions, job, repeats, text_len, start, count,
                       same_fid=None):
    fid_line = (
        f"let fid = {same_fid}usize;"
        if same_fid is not None
        else "let fid = (start + k) % kmp500_pkg::FUNCS.len();"
    )
    start_line = (
        "" if same_fid is not None else f"    let start: usize = {start};\n"
    )
    return f"""mod kmp500_pkg;

fn next_byte(state: &mut u64) -> u8 {{
    *state = (*state * 37 + 17) % 1_000_003;
    (97 + (*state % 4)) as u8
}}

fn main() {{
    let job: i64 = {job};
    let repeats: usize = {repeats};
    let n: usize = {text_len};
{start_line.rstrip()}
    let count: usize = {count};
    let m = 16usize + (job as usize % 33);
    let mut pat = vec![0u8; m];
    let mut pstate = 1u64 + (((job as i128 * 104_729i128 + 12_345i128) % 1_000_002i128) as u64);
    for p in &mut pat {{ *p = next_byte(&mut pstate); }}
    let mut text = vec![0u8; n];
    let mut state = 1u64 + (((job as i128 * 7_919i128 + 777i128) % 1_000_002i128) as u64);
    let mut i = 0usize;
    while i < n {{
        let mut f = 0;
        while f < 97 && i < n {{ text[i] = next_byte(&mut state); i += 1; f += 1; }}
        let mut j = 0usize;
        while j < m && i < n {{ text[i] = pat[j]; i += 1; j += 1; }}
    }}
    let mut total: i64 = 0;
    for _ in 0..repeats {{
        for k in 0..count {{
            {fid_line}
            total += kmp500_pkg::FUNCS[fid](&text, &pat);
        }}
    }}
    println!("{{}} {{}}", job, total);
}}
"""


def go_script_source(functions, job, repeats, text_len, start, count,
                     same_fid=None):
    fid_line = (
        f"fid := {same_fid}"
        if same_fid is not None
        else "fid := int((start + k) % int64(len(kmp500Funcs)))"
    )
    start_line = (
        "" if same_fid is not None else f"\tconst start int64 = {start}\n"
    )
    return f"""package main
import "fmt"
func nextByte(state *uint64) byte {{
\t*state = (*state*37 + 17) % 1000003
\treturn byte(97 + (*state % 4))
}}
func main() {{
\tconst job int64 = {job}
\tconst repeats int64 = {repeats}
\tconst n int64 = {text_len}
{start_line.rstrip()}
\tconst count int64 = {count}
\tm := 16 + int(job%33)
\tpat := make([]byte, m)
\tpstate := uint64(1 + ((job*104729 + 12345) % 1000002))
\tfor j := 0; j < m; j++ {{ pat[j] = nextByte(&pstate) }}
\ttext := make([]byte, int(n))
\tstate := uint64(1 + ((job*7919 + 777) % 1000002))
\ti := 0
\tfor i < int(n) {{
\t\tf := 0
\t\tfor f < 97 && i < int(n) {{ text[i] = nextByte(&state); i++; f++ }}
\t\tj := 0
\t\tfor j < m && i < int(n) {{ text[i] = pat[j]; i++; j++ }}
\t}}
\tvar total int64
\tfor r := int64(0); r < repeats; r++ {{
\t\tfor k := int64(0); k < count; k++ {{
\t\t\t{fid_line}
\t\t\ttotal += kmp500Funcs[fid](text, pat)
\t\t}}
\t}}
\tfmt.Printf("%d %d\\n", job, total)
}}
"""


def zig_script_source(functions, job, repeats, text_len, start, count,
                      same_fid=None):
    m = 16 + (job % 33)
    pstate = 1 + ((job * 104729 + 12345) % 1000002)
    state0 = 1 + ((job * 7919 + 777) % 1000002)
    if same_fid is not None:
        start_line = ""
        fid_line = f"            const fid: usize = {same_fid};\n"
    else:
        start_line = f"    const start: usize = {start};\n"
        fid_line = (
            f"            const fid: usize = "
            f"@intCast((start + k) % {functions});\n"
        )
    return f"""const c = @cImport({{
    @cInclude("stdio.h");
    @cInclude("stdlib.h");
}});

const KmpFn = *const fn ([*]const u8, c_int, [*]const u8,
                         c_int) callconv(.c) i64;
extern var kmp500_funcs: [{functions}]KmpFn;

fn nextByte(state: *u64) u8 {{
    state.* = (state.* * 37 + 17) % 1000003;
    return @intCast(97 + (state.* % 4));
}}

pub fn main() u8 {{
    const job: c_int = {job};
    const repeats: usize = {repeats};
    const n: c_int = {text_len};
    const count: usize = {count};
    const m: c_int = {m};
{start_line}
    const pat_raw = c.malloc(@as(usize, @intCast(m))) orelse return 2;
    const pat: [*]u8 = @ptrCast(pat_raw);
    const text_raw = c.malloc(@as(usize, @intCast(n))) orelse return 2;
    const text: [*]u8 = @ptrCast(text_raw);

    const mm: usize = @intCast(m);
    const nn: usize = @intCast(n);
    var pstate: u64 = {pstate};
    var jj: usize = 0;
    while (jj < mm) : (jj += 1) {{
        pat[jj] = nextByte(&pstate);
    }}

    var state: u64 = {state0};
    var i: usize = 0;
    while (i < nn) {{
        var f: usize = 0;
        while (f < 97 and i < nn) {{
            text[i] = nextByte(&state);
            i += 1;
            f += 1;
        }}
        var j: usize = 0;
        while (j < mm and i < nn) {{
            text[i] = pat[j];
            i += 1;
            j += 1;
        }}
    }}

    var total: i64 = 0;
    var r: usize = 0;
    while (r < repeats) : (r += 1) {{
        var k: usize = 0;
        while (k < count) : (k += 1) {{
{fid_line}            total += kmp500_funcs[fid](text, n, pat, m);
        }}
    }}
    _ = c.printf("%d %lld\\n", job, total);
    c.free(text_raw);
    c.free(pat_raw);
    return 0;
}}
"""


def compile_scripts(
    kind,
    functions,
    partitions,
    repeats,
    text_len,
    files,
    build_dir,
    cc,
    compile_jobs,
):
    script_sources = []
    bins = []
    commands = []
    for job, (start, count) in enumerate(partitions):
        if kind == "c":
            src = c_script_source(functions, job, repeats, text_len, start, count)
            path = os.path.join(build_dir, f"kmp500_script_c_{job:03d}.c")
        elif kind == "rust":
            src = rust_script_source(functions, job, repeats, text_len, start, count)
            path = os.path.join(build_dir, f"kmp500_script_rust_{job:03d}.rs")
        elif kind == "go":
            src = go_script_source(functions, job, repeats, text_len, start, count)
            path = os.path.join(build_dir, f"kmp500_script_go_{job:03d}.go")
        else:
            raise ValueError(kind)
        with open(path, "w", encoding="utf-8") as f:
            f.write(src)
        script_sources.append(path)
        out = os.path.join(build_dir, f"kmp500_bin_{kind}_{job:03d}")
        bins.append(out)
        if kind == "c":
            cmd = [cc, "-O3", "-o", out, files["c_pkg"], path]
        elif kind == "rust":
            cmd = ["rustc", "-O", "-o", out, path]
        else:
            cmd = ["go", "build", "-o", out, files["go_pkg"], path]
        commands.append((job, cmd))

    t0 = time.perf_counter()
    per_script = []
    with ThreadPoolExecutor(max_workers=compile_jobs) as pool:
        futs = [
            (job, cmd, pool.submit(base.build_measured, cmd))
            for job, cmd in commands
        ]
        for job, cmd, fut in futs:
            st = fut.result()
            st["job"] = job
            st["cmd"] = " ".join(cmd)
            per_script.append(st)
    compile_wall = time.perf_counter() - t0
    per_script.sort(key=lambda x: x["job"])
    stats = {
        "scripts": len(per_script),
        "compile_jobs": compile_jobs,
        "wall_s": compile_wall,
        "cpu_s": sum(x["cpu_s"] for x in per_script),
        "cpu_user_s": sum(x["cpu_user_s"] for x in per_script),
        "cpu_sys_s": sum(x["cpu_sys_s"] for x in per_script),
        "rss_sum_bytes": sum(x["max_rss_bytes"] for x in per_script),
        "rss_avg_bytes": statistics.mean(
            x["max_rss_bytes"] for x in per_script
        ),
        "rss_max_bytes": max(x["max_rss_bytes"] for x in per_script),
        "script_source_bytes": sum(os.path.getsize(p) for p in script_sources),
        "binary_bytes": sum(os.path.getsize(p) for p in bins),
        "per_script": per_script,
    }
    return bins, stats


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--functions", type=int, default=5000)
    ap.add_argument("--runtimes", "--jobs", dest="runtimes", type=int, default=30)
    ap.add_argument("--per-runtime", type=int, default=167)
    ap.add_argument("--repeats", type=int, default=1)
    ap.add_argument("--text-len", type=int, default=4096)
    ap.add_argument(
        "--languages",
        default="c,rust,go",
        help="compiled languages to recompile per script (subset of c,rust,go)",
    )
    ap.add_argument("--compile-jobs", type=int, default=8)
    ap.add_argument("--json-out", default="")
    args = ap.parse_args()
    selected = [x.strip() for x in args.languages.split(",") if x.strip()]
    bad = [x for x in selected if x not in ("c", "rust", "go")]
    if bad:
        ap.error(f"unknown compiled language(s): {', '.join(bad)}")
    if not os.path.exists(TJ):
        raise SystemExit("tj binary not found; run `make` first")
    if args.runtimes < 1 or args.functions < 1 or args.compile_jobs < 1:
        ap.error("runtimes/functions/compile-jobs must be positive")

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

    build_dir = tempfile.mkdtemp(prefix="tj-kmp5000-recompile-")
    try:
        files = base.generate_packages(build_dir, args.functions)
        cc = os.environ.get(
            "CC", "clang" if shutil.which("clang") else "cc"
        )

        compile_stats = {}
        bins = {}
        for kind in selected:
            if kind == "rust" and not shutil.which("rustc"):
                print("skip rust: rustc not found", file=sys.stderr)
                continue
            if kind == "go" and not shutil.which("go"):
                print("skip go: go not found", file=sys.stderr)
                continue
            print(f"\n=== compiling {args.runtimes} {kind} scripts ===", flush=True)
            bins[kind], compile_stats[kind] = compile_scripts(
                kind,
                args.functions,
                partitions,
                args.repeats,
                args.text_len,
                files,
                build_dir,
                cc,
                args.compile_jobs,
            )
            st = compile_stats[kind]
            print(
                f"{kind}: scripts={st['scripts']} compile_jobs={st['compile_jobs']} "
                f"wall={st['wall_s']:.3f}s cpu={st['cpu_s']:.3f}s "
                f"rss_per_script_avg={st['rss_avg_bytes'] / 1048576:.2f}MB "
                f"rss_sum={st['rss_sum_bytes'] / 1048576:.2f}MB",
                flush=True,
            )

        # C binaries provide expected outputs for all languages.
        if "c" in bins:
            c_bins = bins["c"]
        else:
            print(
                "note: C not selected; building one C reference binary for expected outputs",
                file=sys.stderr,
            )
            ref_bin = os.path.join(build_dir, "kmp500_ref_c")
            base.build(
                [cc, "-O3", "-o", ref_bin, files["c_pkg"], files["c_worker"]]
            )
            c_bins = None

        expected = {}
        for job in range(args.runtimes):
            start, count = partitions[job]
            if c_bins is not None:
                cmd = [c_bins[job]]
            else:
                cmd = [
                    ref_bin,
                    str(job),
                    str(args.repeats),
                    str(args.text_len),
                    str(args.per_runtime),
                    str(start),
                    str(count),
                ]
            p = base.run(cmd, timeout=120)
            if p.returncode != 0:
                raise RuntimeError(
                    f"C expected-output run failed job {job}: {p.stderr}"
                )
            expected[job] = p.stdout.strip()

        labels = {
            "c": "C (clang -O3)",
            "rust": "Rust (rustc -O)",
            "go": "Go 1.22.4",
        }
        runtime_results = {}
        for kind in bins:
            commands = [(job, [bin_path]) for job, bin_path in enumerate(bins[kind])]
            res = base.concurrent_run(commands, expected, labels[kind])
            runtime_results[kind] = res
            print(
                f"{labels[kind]:<18} 30-run wall={res['wall_s']:.3f}s "
                f"cpu={res['cpu_s']:.3f}s "
                f"sumRSS={res['rss_sum_bytes'] / 1048576:.2f}MB "
                f"maxRSS={res['rss_max_bytes'] / 1048576:.2f}MB",
                flush=True,
            )

        print("\n=== Per-script recompile summary ===")
        print(
            f"{'implementation':<18} {'scripts':>7} {'compile_s':>9} "
            f"{'comp_cpu':>9} {'comp_RSSsum':>11} {'comp_RSSavg':>11} "
            f"{'30run_s':>8} {'30run_cpu':>9} {'30run_RSS':>10} "
            f"{'total_s':>8} {'total_cpu':>10} {'total_mem':>10} "
            f"{'maxRSS':>8} {'medRSS':>8}"
        )
        print("-" * 142)
        summary = {}
        for kind in bins:
            label = labels[kind]
            cst = compile_stats[kind]
            r = runtime_results[kind]
            comp_rss_sum = cst["rss_sum_bytes"] / 1048576.0
            comp_rss_avg = cst["rss_avg_bytes"] / 1048576.0
            run_rss = r["rss_sum_bytes"] / 1048576.0
            total_wall = cst["wall_s"] + r["wall_s"]
            total_cpu = cst["cpu_s"] + r["cpu_s"]
            total_mem = comp_rss_sum + run_rss
            summary[kind] = {
                "label": label,
                "compile_wall_s": cst["wall_s"],
                "compile_cpu_s": cst["cpu_s"],
                "compile_rss_sum_mb": comp_rss_sum,
                "compile_rss_avg_mb": comp_rss_avg,
                "compile_jobs": cst["compile_jobs"],
                "runtime_wall_s": r["wall_s"],
                "runtime_cpu_s": r["cpu_s"],
                "runtime_rss_sum_mb": run_rss,
                "runtime_rss_max_mb": r["rss_max_bytes"] / 1048576.0,
                "runtime_rss_median_mb": r["rss_median_bytes"] / 1048576.0,
                "total_wall_s": total_wall,
                "total_cpu_s": total_cpu,
                "total_mem_mb": total_mem,
                "script_source_bytes": cst["script_source_bytes"],
                "binary_bytes": cst["binary_bytes"],
            }
            print(
                f"{label:<18} {cst['scripts']:7d} {cst['wall_s']:9.3f} "
                f"{cst['cpu_s']:9.3f} {comp_rss_sum:11.2f} {comp_rss_avg:11.2f} "
                f"{r['wall_s']:8.3f} {r['cpu_s']:9.3f} {run_rss:10.2f} "
                f"{total_wall:8.3f} {total_cpu:10.3f} {total_mem:10.2f} "
                f"{r['rss_max_bytes'] / 1048576.0:8.2f} "
                f"{r['rss_median_bytes'] / 1048576.0:8.2f}"
            )

        print(
            f"\ncoverage={len(covered)}/{args.functions}; "
            f"runtimes={args.runtimes}; repeats={args.repeats}; "
            f"text_len={args.text_len}; compile_jobs={args.compile_jobs}"
        )
        print(
            "compile_rss_sum = sum of 30 per-compiler peak RSS values "
            "(compilers run with compile_jobs parallelism); "
            "total_cpu = compile CPU + 30-run CPU; "
            "total_mem = compile_rss_sum + 30-run sum RSS."
        )

        if args.json_out:
            with open(args.json_out, "w", encoding="utf-8") as f:
                json.dump(
                    {
                        "config": vars(args),
                        "summary": summary,
                        "compile_stats": compile_stats,
                        "runtime_results": runtime_results,
                    },
                    f,
                    indent=2,
                )
    finally:
        shutil.rmtree(build_dir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
