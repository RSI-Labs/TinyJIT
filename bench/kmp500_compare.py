#!/usr/bin/env python3
"""KMP-500 package benchmark: 500 named KMP functions per language package.

Each generated package contains N (default 500) differently named KMP count
functions.  Every runtime process loads the entire package into memory and
executes `per_runtime` functions (default 5 -> 100 runtimes cover all 500).
TinyJIT runs through one Phase 2 shared cache daemon + lazy ARM64 JIT:
the 500-function KMP package is compiled once and mmap-shared by all runtimes,
and each worker JIT-compiles only the functions it actually calls.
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
    ("tinyjit-cache", "TinyJIT shared cache+JIT"),
]


def run(cmd, env=None, timeout=900):
    return subprocess.run(
        cmd,
        cwd=ROOT,
        env=env,
        text=True,
        capture_output=True,
        timeout=timeout,
    )


def build(cmd):
    p = run(cmd, timeout=600)
    if p.returncode != 0:
        raise RuntimeError(
            f"build failed: {' '.join(cmd)}\nstdout:\n{p.stdout}\nstderr:\n{p.stderr}"
        )


def maxrss_bytes(ru):
    if sys.platform == "darwin":
        return int(ru.ru_maxrss)
    return int(ru.ru_maxrss) * 1024


def reap_child(proc, timeout=10.0):
    deadline = time.perf_counter() + timeout
    while True:
        try:
            pid, status, ru = os.wait4(proc.pid, os.WNOHANG)
        except ChildProcessError:
            pid, status, ru = proc.pid, 0, None
        if pid != 0:
            proc.returncode = os.waitstatus_to_exitcode(status)
            return ru, status
        if time.perf_counter() >= deadline:
            proc.kill()
            _, status, ru = os.wait4(proc.pid, 0)
            proc.returncode = os.waitstatus_to_exitcode(status)
            return ru, status
        time.sleep(0.01)


def concurrent_run(commands, expected, label, env=None):
    procs = []
    t0 = time.perf_counter()
    for job, cmd in commands:
        p = subprocess.Popen(
            cmd,
            cwd=ROOT,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
        )
        procs.append((job, p, cmd))
    cpu_user = 0.0
    cpu_sys = 0.0
    rss_list = []
    for job, p, cmd in procs:
        ru, status = reap_child(p, timeout=300.0)
        code = os.waitstatus_to_exitcode(status)
        data = p.stdout.read() if p.stdout else b""
        if p.stdout:
            p.stdout.close()
        p.returncode = code
        if code != 0:
            diag = run(cmd, env=env, timeout=120)
            raise RuntimeError(
                f"{label}: job {job} exited {code}\n"
                f"stdout:\n{diag.stdout}\nstderr:\n{diag.stderr}"
            )
        out = data.decode("utf-8", "replace").strip()
        if out != expected[job]:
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
        "rss_sum_bytes": sum(rss_list),
        "rss_max_bytes": max(rss_list) if rss_list else 0,
        "rss_median_bytes": statistics.median(rss_list) if rss_list else 0,
    }


def start_cache_daemon(cache_max, env):
    sock_dir = tempfile.mkdtemp(prefix="tj-kmp500-cache-")
    sock = os.path.join(sock_dir, "cache.sock")
    proc = subprocess.Popen(
        [TJ, "--cache-daemon", sock, "--cache-max-bytes", str(cache_max)],
        cwd=ROOT,
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    deadline = time.perf_counter() + 8.0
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
    ru, _status = reap_child(proc, timeout=10.0)
    shutil.rmtree(sock_dir, ignore_errors=True)
    return ru


def worker_tail_source(lang, funcs_count):
    """Generate the common deterministic workload code for non-TinyJIT ports."""
    if lang == "c":
        return f"""
static unsigned int next_byte(unsigned long long *state) {{
  *state = (*state * 37ULL + 17ULL) % 1000003ULL;
  return 97u + (unsigned int)(*state % 4ULL);
}}
int main(int argc, char **argv) {{
  int job = argc > 1 ? atoi(argv[1]) : 0;
  int repeats = argc > 2 ? atoi(argv[2]) : 2;
  int n = argc > 3 ? atoi(argv[3]) : 131072;
  int per = argc > 4 ? atoi(argv[4]) : {max(1, funcs_count // 100)};
  if (job < 0) job = 0;
  if (repeats < 0) repeats = 0;
  if (n < 0) n = 0;
  if (per < 1) per = 1;
  int start = argc > 5 ? atoi(argv[5]) : job * per;
  int count = argc > 6 ? atoi(argv[6]) : per;
  int same_fid = argc > 7 ? atoi(argv[7]) : -1;
  if (start < 0) start = 0;
  if (count < 0) count = 0;
  int m = 16 + (job % 33);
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
  long long base = start;
  for (int r = 0; r < repeats; r++) {{
    for (int k = 0; k < count; k++) {{
      int fid = (int)((base + k) % {funcs_count}LL);
      if (same_fid >= 0) fid = same_fid;
      total += kmp500_funcs[fid](text, n, pat, m);
    }}
  }}
  printf("%d %lld\\n", job, total);
  free(text);
  free(pat);
  return 0;
}}
"""
    if lang == "rust":
        return f"""
fn next_byte(state: &mut u64) -> u8 {{
    *state = (*state * 37 + 17) % 1_000_003;
    (97 + (*state % 4)) as u8
}}
fn main() {{
    let args: Vec<String> = std::env::args().skip(1).collect();
    let parse = |i: usize, d: i64| -> i64 {{
        args.get(i).and_then(|s| s.parse::<i64>().ok()).unwrap_or(d)
    }};
    let job = parse(0, 0).max(0);
    let repeats = parse(1, 2).max(0) as usize;
    let n = parse(2, 131072).max(0) as usize;
    let per = parse(3, {max(1, funcs_count // 100)}).max(1) as usize;
    let start = parse(4, job * (per as i64)).max(0) as usize;
    let count = parse(5, per as i64).max(0) as usize;
    let same_fid = parse(6, -1);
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
    let base = start;
    for _ in 0..repeats {{
        for k in 0..count {{
            let fid = (base + k) % kmp500_pkg::FUNCS.len();
            let fid = if same_fid >= 0 {{ same_fid as usize }} else {{ fid }};
            total += kmp500_pkg::FUNCS[fid](&text, &pat);
        }}
    }}
    println!("{{}} {{}}", job, total);
}}
"""
    if lang == "go":
        return f"""
func nextByte(state *uint64) byte {{
	*state = (*state*37 + 17) % 1000003
	return byte(97 + (*state % 4))
}}
func argInt(args []string, idx int, def int64) int64 {{
	if idx < len(args) {{
		if v, err := strconv.ParseInt(args[idx], 10, 64); err == nil {{ return v }}
	}}
	return def
}}
func main() {{
	args := os.Args[1:]
	job := argInt(args, 0, 0)
	if job < 0 {{ job = 0 }}
	repeats := argInt(args, 1, 2)
	if repeats < 0 {{ repeats = 0 }}
	n := argInt(args, 2, 131072)
	if n < 0 {{ n = 0 }}
	per := argInt(args, 3, {max(1, funcs_count // 100)})
	if per < 1 {{ per = 1 }}
	start := argInt(args, 4, job*per)
	if start < 0 {{ start = 0 }}
	count := argInt(args, 5, per)
	if count < 0 {{ count = 0 }}
	sameFid := argInt(args, 6, -1)
	m := 16 + int(job%33)
	pat := make([]byte, m)
	pstate := uint64(1 + ((job*104729 + 12345) % 1000002))
	for j := 0; j < m; j++ {{ pat[j] = nextByte(&pstate) }}
	text := make([]byte, int(n))
	state := uint64(1 + ((job*7919 + 777) % 1000002))
	i := 0
	for i < int(n) {{
		f := 0
		for f < 97 && i < int(n) {{ text[i] = nextByte(&state); i++; f++ }}
		j := 0
		for j < m && i < int(n) {{ text[i] = pat[j]; i++; j++ }}
	}}
	var total int64
	base := start
	for r := int64(0); r < repeats; r++ {{
		for k := int64(0); k < count; k++ {{
			fid := int((base + k) % int64(len(kmp500Funcs)))
			if sameFid >= 0 {{ fid = int(sameFid) }}
			total += kmp500Funcs[fid](text, pat)
		}}
	}}
	fmt.Printf("%d %d\\n", job, total)
}}
"""
    if lang == "python":
        return f"""
def main():
    args = sys.argv[1:]
    job = max(0, int(args[0])) if len(args) > 0 else 0
    repeats = max(0, int(args[1])) if len(args) > 1 else 2
    n = max(0, int(args[2])) if len(args) > 2 else 131072
    per = max(1, int(args[3])) if len(args) > 3 else {max(1, funcs_count // 100)}
    start = max(0, int(args[4])) if len(args) > 4 else job * per
    count = max(0, int(args[5])) if len(args) > 5 else per
    same_fid = int(args[6]) if len(args) > 6 else -1
    m = 16 + (job % 33)
    pat = bytearray(m)
    pstate = 1 + ((job * 104729 + 12345) % 1000002)
    for j in range(m):
        pstate = (pstate * 37 + 17) % 1000003
        pat[j] = 97 + (pstate % 4)
    text = bytearray(n)
    state = 1 + ((job * 7919 + 777) % 1000002)
    i = 0
    while i < n:
        f = 0
        while f < 97 and i < n:
            state = (state * 37 + 17) % 1000003
            text[i] = 97 + (state % 4)
            i += 1
            f += 1
        j = 0
        while j < m and i < n:
            text[i] = pat[j]
            i += 1
            j += 1
    assert len(kmp500_pkg.FUNCS) == {funcs_count}
    total = 0
    funcs = kmp500_pkg.FUNCS
    base = start
    for _ in range(repeats):
        for k in range(count):
            fid = (base + k) % len(funcs)
            if same_fid >= 0:
                fid = same_fid
            total += funcs[fid](text, pat)
    print(f"{{job}} {{total}}")

if __name__ == "__main__":
    main()
"""
    if lang == "js":
        return f"""
const funcs = require("./kmp500_pkg.js");
if (funcs.length !== {funcs_count}) throw new Error("bad package size");
const args = process.argv.slice(2);
const job = Math.max(0, args.length > 0 ? Number(args[0]) : 0);
const repeats = Math.max(0, args.length > 1 ? Number(args[1]) : 2);
const n = Math.max(0, args.length > 2 ? Number(args[2]) : 131072);
const per = Math.max(1, args.length > 3 ? Number(args[3]) : {max(1, funcs_count // 100)});
const start = Math.max(0, args.length > 4 ? Number(args[4]) : job * per);
const count = Math.max(0, args.length > 5 ? Number(args[5]) : per);
const sameFid = args.length > 6 ? Number(args[6]) : -1;
const m = 16 + (job % 33);
const pat = new Uint8Array(m);
let pstate = 1 + ((job * 104729 + 12345) % 1000002);
for (let j = 0; j < m; j++) {{
  pstate = (pstate * 37 + 17) % 1000003;
  pat[j] = 97 + (pstate % 4);
}}
const text = new Uint8Array(n);
let state = 1 + ((job * 7919 + 777) % 1000002);
let i = 0;
while (i < n) {{
  let f = 0;
  while (f < 97 && i < n) {{
    state = (state * 37 + 17) % 1000003;
    text[i++] = 97 + (state % 4);
    f++;
  }}
  let j = 0;
  while (j < m && i < n) text[i++] = pat[j++];
}}
let total = 0;
const base = start;
for (let r = 0; r < repeats; r++) {{
  for (let k = 0; k < count; k++) {{
    const fid = (base + k) % funcs.length;
    const same = sameFid >= 0 ? sameFid : fid;
    total += funcs[same](text, pat);
  }}
}}
console.log(job, total);
"""
    if lang == "lua":
        return """
local funcs = dofile("__PKG_PATH__")
if #funcs ~= __FUNCS_COUNT__ then error("bad package size") end
local job = math.max(0, tonumber(arg and arg[1]) or 0)
local repeats = math.max(0, tonumber(arg and arg[2]) or 2)
local n = math.max(0, tonumber(arg and arg[3]) or 131072)
local per = math.max(1, tonumber(arg and arg[4]) or 5)
local start = tonumber(arg and arg[5])
if start == nil then start = job * per end
start = math.max(0, start)
local count = tonumber(arg and arg[6])
if count == nil then count = per end
count = math.max(0, count)
local same_fid = tonumber(arg and arg[7])
if same_fid == nil then same_fid = -1 end
local m = 16 + (job % 33)
local pat_t = {}
local pstate = 1 + ((job * 104729 + 12345) % 1000002)
for j = 1, m do
  pstate = (pstate * 37 + 17) % 1000003
  pat_t[j] = 97 + (pstate % 4)
end
local unpack_fn = table.unpack or unpack
local pat = string.char(unpack_fn(pat_t, 1, m))
local text_t = {}
local state = 1 + ((job * 7919 + 777) % 1000002)
local i = 0
while i < n do
  local f = 0
  while f < 97 and i < n do
    state = (state * 37 + 17) % 1000003
    i = i + 1
    text_t[i] = 97 + (state % 4)
    f = f + 1
  end
  local j = 0
  while j < m and i < n do
    j = j + 1
    i = i + 1
    text_t[i] = pat_t[j]
  end
end
local chunks = {}
local step = 2048
local base_i = 1
while base_i <= n do
  local stop = base_i + step - 1
  if stop > n then stop = n end
  chunks[#chunks + 1] = string.char(unpack_fn(text_t, base_i, stop))
  base_i = stop + 1
end
local text = table.concat(chunks)
text_t = nil
local total = 0
local base = start
for _ = 1, repeats do
  for k = 0, count - 1 do
    local fid = (base + k) % #funcs + 1
    if same_fid >= 0 then fid = same_fid + 1 end
    total = total + funcs[fid](text, pat)
  end
end
print(job .. " " .. total)
"""
    raise ValueError(lang)


def generate_packages(
    build_dir, functions, tinyjit_raw_kmp=False, same_function=False
):
    files = {}
    # ---------------- TinyJIT package + worker ----------------
    if tinyjit_raw_kmp:
        tj_fn = """export fn kmp___NAME__(textp: raw_ptr<u8>, n: int, patp: raw_ptr<u8>, m: int, pi_p: raw_ptr<int>): int {
  if (m == 0 || m > n) {
    return 0;
  }
  let j = 0;
  let i = 1;
  while (i < m) {
    let c = patp[i];
    while (j > 0 && c != patp[j]) {
      j = pi_p[j - 1];
    }
    if (c == patp[j]) {
      j = j + 1;
    }
    pi_p[i] = j;
    i = i + 1;
  }
  j = 0;
  let hits = 0;
  i = 0;
  while (i < n) {
    let c = textp[i];
    while (j > 0 && c != patp[j]) {
      j = pi_p[j - 1];
    }
    if (c == patp[j]) {
      j = j + 1;
    }
    if (j == m) {
      hits = hits + 1;
      j = pi_p[j - 1];
    }
    i = i + 1;
  }
  return hits * 1024 + __SALT__;
}
"""
        alloc_pat = "  let pat: raw_slice<u8> = raw_alloc<u8>(m);"
        alloc_text = "  let text: raw_slice<u8> = raw_alloc<u8>(n);"
        alloc_pi = "  let pi_buf: raw_slice<int> = raw_alloc<int>(m);\n"
        ptr_defs = (
            "  let tptr: raw_ptr<u8> = raw_ptr_of(text);\n"
            "  let pptr: raw_ptr<u8> = raw_ptr_of(pat);\n"
            "  let piptr: raw_ptr<int> = raw_ptr_of(pi_buf);\n"
        )
        call_args = "tptr, n, pptr, m, piptr"
        free_bufs = (
            "  raw_free_memory(text);\n"
            "  raw_free_memory(pat);\n"
            "  raw_free_memory(pi_buf);\n"
        )
    else:
        tj_fn = """export fn kmp___NAME__(text: byte_array, pat: byte_array): int {
  let n = len(text);
  let m = len(pat);
  if (m == 0 || m > n) {
    return 0;
  }
  let pi = int_array(m, 0);
  let j = 0;
  let i = 1;
  while (i < m) {
    let c = pat[i];
    while (j > 0 && c != pat[j]) {
      j = pi[j - 1];
    }
    if (c == pat[j]) {
      j = j + 1;
    }
    pi[i] = j;
    i = i + 1;
  }
  j = 0;
  let hits = 0;
  i = 0;
  while (i < n) {
    let c = text[i];
    while (j > 0 && c != pat[j]) {
      j = pi[j - 1];
    }
    if (c == pat[j]) {
      j = j + 1;
    }
    if (j == m) {
      hits = hits + 1;
      j = pi[j - 1];
    }
    i = i + 1;
  }
  return hits * 1024 + __SALT__;
}
"""
        alloc_pat = "  let pat = byte_array(m);"
        alloc_text = "  let text = byte_array(n);"
        alloc_pi = ""
        ptr_defs = ""
        call_args = "text, pat"
        free_bufs = ""
    # Modules are limited to 127 fields (register window); put the 500 named
    # functions into nested groups of at most 100 so the whole package still
    # contains all 500 distinct KMP functions without changing the VM.
    group_size = 100
    tj_pkg_parts = []
    for gstart in range(0, functions, group_size):
        gend = min(functions, gstart + group_size)
        tj_pkg_parts.append(f"module G{gstart // group_size} {{\n")
        for fid in range(gstart, gend):
            tj_pkg_parts.append(
                "  "
                + tj_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                ).replace("\n", "\n  ").rstrip()
                + "\n"
            )
        tj_pkg_parts.append("}\n")
    tj_pkg_dir = os.path.join(build_dir, "tj_pkg")
    os.makedirs(tj_pkg_dir, exist_ok=True)
    pkg_tj = os.path.join(tj_pkg_dir, "kmp500.tj")
    with open(pkg_tj, "w", encoding="utf-8") as f:
        f.write("".join(tj_pkg_parts))
    files["tinyjit_pkg"] = pkg_tj

    if same_function:
        builder_lines = []
        run_sig = "fn run_job(job, repeats, n, start, count, same_fid) {"
        call_block = (
            f"      total = total + K.G0.kmp_000({call_args});"
        )
        worker_tail = (
            "let job = arg(0);\n"
            "if (job == nil) { job = 0; }\n"
            "let repeats = arg(1);\n"
            "if (repeats == nil) { repeats = 2; }\n"
            "let n = arg(2);\n"
            "if (n == nil) { n = 131072; }\n"
            "let per = arg(3);\n"
            f"if (per == nil) {{ per = {max(1, functions // 100)}; }}\n"
            "let start = arg(4);\n"
            "if (start == nil) { start = job * per; }\n"
            "let count = arg(5);\n"
            "if (count == nil) { count = per; }\n"
            "let same_fid = arg(6);\n"
            "if (same_fid == nil) { same_fid = -1; }\n"
            "let total = run_job(job, repeats, n, start, count, same_fid);\n"
        )
    else:
        builder_lines = [
            "fn build_funcs() {",
            "  let mp = map();",
        ]
        for fid in range(functions):
            group = fid // group_size
            builder_lines.append(
                f"  map_set(mp, {fid}, K.G{group}.kmp_{fid:03d});"
            )
        builder_lines.extend(["  return mp;", "}"])
        run_sig = "fn run_job(funcs, job, repeats, n, start, count, same_fid) {"
        call_block = (
            "      let fid = same_fid;\n"
            "      if (fid < 0) {\n"
            f"        fid = (base + k) % {functions};\n"
            "      }\n"
            "      let call = map_get(funcs, fid);\n"
            f"      total = total + call({call_args});"
        )
        worker_tail = (
            "let funcs = build_funcs();\n"
            "let job = arg(0);\n"
            "if (job == nil) { job = 0; }\n"
            "let repeats = arg(1);\n"
            "if (repeats == nil) { repeats = 2; }\n"
            "let n = arg(2);\n"
            "if (n == nil) { n = 131072; }\n"
            "let per = arg(3);\n"
            f"if (per == nil) {{ per = {max(1, functions // 100)}; }}\n"
            "let start = arg(4);\n"
            "if (start == nil) { start = job * per; }\n"
            "let count = arg(5);\n"
            "if (count == nil) { count = per; }\n"
            "let same_fid = arg(6);\n"
            "if (same_fid == nil) { same_fid = -1; }\n"
            "let total = run_job(funcs, job, repeats, n, start, count, same_fid);\n"
        )
    tj_worker = os.path.join(build_dir, "kmp500_worker.tj")
    with open(tj_worker, "w", encoding="utf-8") as f:
        f.write(
            f"""import "kmp500" as K;
{chr(10).join(builder_lines)}
{run_sig}
  let m = 16 + (job % 33);
{alloc_pat}
  let pstate = 1 + ((job * 104729 + 12345) % 1000002);
  let j = 0;
  while (j < m) {{
    pstate = (pstate * 37 + 17) % 1000003;
    pat[j] = 97 + (pstate % 4);
    j = j + 1;
  }}
{alloc_text}
{alloc_pi}
  let state = 1 + ((job * 7919 + 777) % 1000002);
  let i = 0;
  while (i < n) {{
    let f = 0;
    while (f < 97 && i < n) {{
      state = (state * 37 + 17) % 1000003;
      text[i] = 97 + (state % 4);
      i = i + 1;
      f = f + 1;
    }}
    j = 0;
    while (j < m && i < n) {{
      text[i] = pat[j];
      i = i + 1;
      j = j + 1;
    }}
  }}
{ptr_defs}
  let total = 0;
  let base = start;
  let r = 0;
  while (r < repeats) {{
    let k = 0;
    while (k < count) {{
{call_block}
      k = k + 1;
    }}
    r = r + 1;
  }}
{free_bufs}  return total;
}}
{worker_tail}print(job, total);
"""
        )
    files["tinyjit_worker"] = tj_worker

    # ---------------- C package + worker ----------------
    c_fn = """static int kmp___NAME__(const unsigned char *text, int n,
                        const unsigned char *pat, int m) {
  if (m == 0 || m > n) return 0;
  int pi[64];
  pi[0] = 0;
  int j = 0;
  for (int i = 1; i < m; i++) {
    unsigned char c = pat[i];
    while (j > 0 && c != pat[j]) j = pi[j - 1];
    if (c == pat[j]) j++;
    pi[i] = j;
  }
  j = 0;
  int hits = 0;
  for (int i = 0; i < n; i++) {
    unsigned char c = text[i];
    while (j > 0 && c != pat[j]) j = pi[j - 1];
    if (c == pat[j]) j++;
    if (j == m) { hits++; j = pi[j - 1]; }
  }
  return hits * 1024 + __SALT__;
}
"""
    c_pkg_path = os.path.join(build_dir, "kmp500_pkg.c")
    with open(c_pkg_path, "w", encoding="utf-8") as f:
        f.write("#include <stddef.h>\n")
        f.write(
            "typedef int (*Kmp500Fn)(const unsigned char *, int, "
            "const unsigned char *, int);\n"
        )
        for fid in range(functions):
            f.write(
                c_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"kmp_{i:03d}" for i in range(functions))
        f.write(f"const Kmp500Fn kmp500_funcs[{functions}] = {{ {refs} }};\n")
    c_worker_path = os.path.join(build_dir, "kmp500_worker.c")
    with open(c_worker_path, "w", encoding="utf-8") as f:
        f.write(
            "#include <stdio.h>\n#include <stdlib.h>\n"
            "typedef int (*Kmp500Fn)(const unsigned char *, int, "
            "const unsigned char *, int);\n"
            f"extern const Kmp500Fn kmp500_funcs[{functions}];\n"
        )
        f.write(worker_tail_source("c", functions))
    files["c_worker"] = c_worker_path
    files["c_pkg"] = c_pkg_path

    # ---------------- Rust package + worker ----------------
    rs_fn = """pub fn kmp___NAME__(text: &[u8], pat: &[u8]) -> i64 {
    let n = text.len();
    let m = pat.len();
    if m == 0 || m > n { return 0; }
    let mut pi = [0usize; 64];
    let mut j = 0usize;
    for i in 1..m {
        let c = pat[i];
        while j > 0 && c != pat[j] { j = pi[j - 1]; }
        if c == pat[j] { j += 1; }
        pi[i] = j;
    }
    j = 0;
    let mut hits = 0i64;
    for &c in text {
        while j > 0 && c != pat[j] { j = pi[j - 1]; }
        if c == pat[j] { j += 1; }
        if j == m { hits += 1; j = pi[j - 1]; }
    }
    hits * 1024 + __SALT__
}
"""
    rs_pkg_path = os.path.join(build_dir, "kmp500_pkg.rs")
    with open(rs_pkg_path, "w", encoding="utf-8") as f:
        f.write("pub type KmpFn = fn(&[u8], &[u8]) -> i64;\n")
        for fid in range(functions):
            f.write(
                rs_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"kmp_{i:03d}" for i in range(functions))
        f.write(f"pub const FUNCS: [KmpFn; {functions}] = [ {refs} ];\n")
    rs_worker_path = os.path.join(build_dir, "kmp500_worker.rs")
    with open(rs_worker_path, "w", encoding="utf-8") as f:
        f.write("mod kmp500_pkg;\n")
        f.write(worker_tail_source("rust", functions))
    files["rust_worker"] = rs_worker_path
    files["rust_pkg"] = rs_pkg_path

    # ---------------- Go package + worker ----------------
    go_fn = """func kmp___NAME__(text []byte, pat []byte) int64 {
	n := len(text)
	m := len(pat)
	if m == 0 || m > n { return 0 }
	var pi [64]int
	j := 0
	for i := 1; i < m; i++ {
		c := pat[i]
		for j > 0 && c != pat[j] { j = pi[j-1] }
		if c == pat[j] { j++ }
		pi[i] = j
	}
	j = 0
	var hits int64
	for i := 0; i < n; i++ {
		c := text[i]
		for j > 0 && c != pat[j] { j = pi[j-1] }
		if c == pat[j] { j++ }
		if j == m { hits++; j = pi[j-1] }
	}
	return hits*1024 + __SALT__
}
"""
    go_pkg_path = os.path.join(build_dir, "kmp500_pkg.go")
    with open(go_pkg_path, "w", encoding="utf-8") as f:
        f.write("package main\n\n")
        for fid in range(functions):
            f.write(
                go_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"kmp_{i:03d}" for i in range(functions))
        f.write(
            f"var kmp500Funcs = [...]func([]byte, []byte) int64{{ {refs} }}\n"
        )
    go_worker_path = os.path.join(build_dir, "kmp500_worker.go")
    with open(go_worker_path, "w", encoding="utf-8") as f:
        f.write(
            "package main\n\nimport (\n\t\"fmt\"\n\t\"os\"\n\t\"strconv\"\n)\n"
        )
        f.write(worker_tail_source("go", functions))
    files["go_worker"] = go_worker_path
    files["go_pkg"] = go_pkg_path

    # ---------------- Zig package ----------------
    zig_fn = """export fn kmp___NAME__(text: [*]const u8, n: c_int,
                             pat: [*]const u8, m: c_int) i64 {
    if (m <= 0 or n < m) return 0;
    const nn: usize = @intCast(n);
    const mm: usize = @intCast(m);
    var pi: [64]usize = undefined;
    pi[0] = 0;
    var j: usize = 0;
    var i: usize = 1;
    while (i < mm) : (i += 1) {
        const ch = pat[i];
        while (j > 0 and ch != pat[j]) j = pi[j - 1];
        if (ch == pat[j]) j += 1;
        pi[i] = j;
    }
    j = 0;
    var hits: i64 = 0;
    i = 0;
    while (i < nn) : (i += 1) {
        const ch = text[i];
        while (j > 0 and ch != pat[j]) j = pi[j - 1];
        if (ch == pat[j]) j += 1;
        if (j == mm) {
            hits += 1;
            j = pi[j - 1];
        }
    }
    return hits * 1024 + __SALT__;
}
"""
    zig_pkg_path = os.path.join(build_dir, "kmp500_pkg.zig")
    with open(zig_pkg_path, "w", encoding="utf-8") as f:
        f.write(
            "const KmpFn = *const fn ([*]const u8, c_int, [*]const u8, "
            "c_int) callconv(.c) i64;\n"
        )
        for fid in range(functions):
            f.write(
                zig_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"&kmp_{i:03d}" for i in range(functions))
        f.write(
            f"export var kmp500_funcs: [{functions}]KmpFn = "
            f".{{ {refs} }};\n"
        )
    files["zig_pkg"] = zig_pkg_path

    # ---------------- Python package + worker ----------------
    py_fn = """def kmp___NAME__(text, pat):
    n = len(text)
    m = len(pat)
    if m == 0 or m > n:
        return 0
    pi = [0] * m
    j = 0
    for i in range(1, m):
        c = pat[i]
        while j > 0 and c != pat[j]:
            j = pi[j - 1]
        if c == pat[j]:
            j += 1
        pi[i] = j
    j = 0
    hits = 0
    for i in range(n):
        c = text[i]
        while j > 0 and c != pat[j]:
            j = pi[j - 1]
        if c == pat[j]:
            j += 1
        if j == m:
            hits += 1
            j = pi[j - 1]
    return hits * 1024 + __SALT__
"""
    py_pkg_path = os.path.join(build_dir, "kmp500_pkg.py")
    with open(py_pkg_path, "w", encoding="utf-8") as f:
        for fid in range(functions):
            f.write(
                py_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"kmp_{i:03d}" for i in range(functions))
        f.write(f"FUNCS = [{refs}]\n")
    py_worker_path = os.path.join(build_dir, "kmp500_worker.py")
    with open(py_worker_path, "w", encoding="utf-8") as f:
        f.write("import sys\nimport kmp500_pkg\n")
        f.write(worker_tail_source("python", functions))
    files["python_worker"] = py_worker_path
    files["python_pkg"] = py_pkg_path

    # ---------------- JS package + worker ----------------
    js_fn = """function kmp___NAME__(text, pat) {
  const n = text.length;
  const m = pat.length;
  if (m === 0 || m > n) return 0;
  const pi = new Int32Array(m);
  let j = 0;
  for (let i = 1; i < m; i++) {
    const c = pat[i];
    while (j > 0 && c !== pat[j]) j = pi[j - 1];
    if (c === pat[j]) j++;
    pi[i] = j;
  }
  j = 0;
  let hits = 0;
  for (let i = 0; i < n; i++) {
    const c = text[i];
    while (j > 0 && c !== pat[j]) j = pi[j - 1];
    if (c === pat[j]) j++;
    if (j === m) { hits++; j = pi[j - 1]; }
  }
  return hits * 1024 + __SALT__;
}
"""
    js_pkg_path = os.path.join(build_dir, "kmp500_pkg.js")
    with open(js_pkg_path, "w", encoding="utf-8") as f:
        for fid in range(functions):
            f.write(
                js_fn.replace("__NAME__", f"{fid:03d}").replace(
                    "__SALT__", str(fid)
                )
            )
        refs = ", ".join(f"kmp_{i:03d}" for i in range(functions))
        f.write(f"module.exports = [{refs}];\n")
    js_worker_path = os.path.join(build_dir, "kmp500_worker.js")
    with open(js_worker_path, "w", encoding="utf-8") as f:
        f.write(worker_tail_source("js", functions))
    files["js_worker"] = js_worker_path
    files["js_pkg"] = js_pkg_path

    # ---------------- Lua package + worker ----------------
    lua_fn = """F[__INDEX__] = function(text, pat)
  local n = #text
  local m = #pat
  if m == 0 or m > n then return 0 end
  local pb = {}
  for i = 1, m do pb[i] = b(pat, i) end
  local pi = {}
  for i = 1, m do pi[i] = 0 end
  local j = 0
  for i = 2, m do
    local c = pb[i]
    while j > 0 and c ~= pb[j + 1] do j = pi[j] end
    if c == pb[j + 1] then j = j + 1 end
    pi[i] = j
  end
  j = 0
  local hits = 0
  for i = 1, n do
    local c = b(text, i)
    while j > 0 and c ~= pb[j + 1] do j = pi[j] end
    if c == pb[j + 1] then j = j + 1 end
    if j == m then hits = hits + 1; j = pi[j] end
  end
  return hits * 1024 + __SALT__
end
"""
    lua_pkg_path = os.path.join(build_dir, "kmp500_pkg.lua")
    with open(lua_pkg_path, "w", encoding="utf-8") as f:
        f.write("local F = {}\nlocal b = string.byte\n")
        for fid in range(functions):
            f.write(
                lua_fn.replace("__INDEX__", str(fid + 1)).replace(
                    "__SALT__", str(fid)
                )
            )
        f.write("return F\n")
    lua_worker_path = os.path.join(build_dir, "kmp500_worker.lua")
    with open(lua_worker_path, "w", encoding="utf-8") as f:
        src = (
            worker_tail_source("lua", functions)
            .replace("__FUNCS_COUNT__", str(functions))
            .replace(
                "__PKG_PATH__",
                lua_pkg_path.replace("\\", "\\\\").replace('"', '\\"'),
            )
        )
        f.write(src)
    files["lua_worker"] = lua_worker_path
    files["luajit_worker"] = lua_worker_path
    files["lua_pkg"] = lua_pkg_path
    return files


def build_measured(cmd, timeout=900):
    t0 = time.perf_counter()
    with tempfile.TemporaryFile() as out_f, tempfile.TemporaryFile() as err_f:
        p = subprocess.Popen(
            cmd, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=out_f, stderr=err_f
        )
        ru, status = reap_child(p, timeout=timeout)
        code = os.waitstatus_to_exitcode(status)
        p.returncode = code
        wall = time.perf_counter() - t0
        if code != 0:
            out_f.seek(0)
            err_f.seek(0)
            raise RuntimeError(
                f"build failed: {' '.join(cmd)}\n"
                f"stdout:\n{out_f.read().decode('utf-8', 'replace')}\n"
                f"stderr:\n{err_f.read().decode('utf-8', 'replace')}"
            )
    cpu_user = ru.ru_utime if ru is not None else 0.0
    cpu_sys = ru.ru_stime if ru is not None else 0.0
    return {
        "wall_s": wall,
        "cpu_user_s": cpu_user,
        "cpu_sys_s": cpu_sys,
        "cpu_s": cpu_user + cpu_sys,
        "max_rss_bytes": maxrss_bytes(ru) if ru is not None else 0,
        "cmd": " ".join(cmd),
    }


def build_ports(files, build_dir, selected, precompile_python=False, precompile_lua=False):
    bins = {}
    build_stats = {}
    cc = os.environ.get("CC", "clang" if shutil.which("clang") else "cc")
    bins["c"] = os.path.join(build_dir, "kmp500_c")
    build_stats["c"] = build_measured(
        [cc, "-O3", "-o", bins["c"], files["c_pkg"], files["c_worker"]]
    )
    if "rust" in selected and shutil.which("rustc"):
        bins["rust"] = os.path.join(build_dir, "kmp500_rust")
        build_stats["rust"] = build_measured(
            ["rustc", "-O", "-o", bins["rust"], files["rust_worker"]]
        )
    if "go" in selected and shutil.which("go"):
        bins["go"] = os.path.join(build_dir, "kmp500_go")
        build_stats["go"] = build_measured(
            [
                "go",
                "build",
                "-o",
                bins["go"],
                files["go_worker"],
                files["go_pkg"],
            ]
        )

    py = shutil.which("python3") or sys.executable
    if precompile_python:
        build([py, "-m", "py_compile", files["python_pkg"]])

    if precompile_lua:
        lua_pkg = files["lua_pkg"]
        worker_src = open(files["lua_worker"], "r", encoding="utf-8").read()
        if "lua" in selected and shutil.which("luac"):
            luac_path = lua_pkg + ".luac"
            build(["luac", "-o", luac_path, lua_pkg])
            worker_luac = os.path.join(build_dir, "kmp500_worker_luac.lua")
            with open(worker_luac, "w", encoding="utf-8") as f:
                f.write(worker_src.replace(lua_pkg, luac_path))
            files["lua_worker"] = worker_luac
            files["lua_bytecode"] = luac_path
        if "luajit" in selected and shutil.which("luajit"):
            ljbc_path = lua_pkg + ".ljbc"
            build(["luajit", "-b", lua_pkg, ljbc_path])
            worker_ljbc = os.path.join(build_dir, "kmp500_worker_ljbc.lua")
            with open(worker_ljbc, "w", encoding="utf-8") as f:
                f.write(worker_src.replace(lua_pkg, ljbc_path))
            files["luajit_worker"] = worker_ljbc
            files["luajit_bytecode"] = ljbc_path
    return bins, build_stats


def worker_command(
    kind,
    job,
    repeats,
    text_len,
    per,
    start,
    count,
    files,
    bins,
    tj_env,
    cache_socket=None,
):
    py = shutil.which("python3") or sys.executable
    args = [
        str(job),
        str(repeats),
        str(text_len),
        str(per),
        str(start),
        str(count),
    ]
    if kind == "c":
        return ({}, [bins["c"]] + args)
    if kind == "rust":
        return ({}, [bins["rust"]] + args)
    if kind == "go":
        return ({}, [bins["go"]] + args)
    if kind == "python":
        return ({}, [py, files["python_worker"]] + args)
    if kind == "bun":
        return ({}, ["bun", files["js_worker"]] + args)
    if kind == "node":
        return ({}, ["node", files["js_worker"]] + args)
    if kind == "lua":
        return ({}, ["lua", files["lua_worker"]] + args)
    if kind == "luajit":
        return ({}, ["luajit", files["luajit_worker"]] + args)
    if kind == "tinyjit":
        cmd = [TJ, "--jit-threshold", "4", files["tinyjit_worker"]]
        for a in args:
            cmd.extend(["--arg", a])
        return (tj_env, cmd)
    if kind == "tinyjit-cache":
        cmd = [
            TJ,
            "--cache-socket",
            cache_socket,
            "--jit-threshold",
            "4",
            files["tinyjit_worker"],
        ]
        for a in args:
            cmd.extend(["--arg", a])
        return (tj_env, cmd)
    raise ValueError(kind)


def ensure_tools(selected):
    checks = {
        "bun": "bun",
        "node": "node",
        "python": "python3",
        "lua": "lua",
        "luajit": "luajit",
        "rust": "rustc",
        "go": "go",
    }
    usable = []
    for kind, label in TARGETS:
        if kind not in selected:
            continue
        tool = checks.get(kind)
        if tool and shutil.which(tool) is None:
            print(f"skip {kind}: {tool} not found", file=sys.stderr)
            continue
        usable.append((kind, label))
    return usable


def run_target(
    kind,
    label,
    runtimes,
    repeats,
    text_len,
    per,
    partitions,
    expected,
    files,
    bins,
    tj_env,
    cache_max,
):
    extra = {}
    if kind == "tinyjit-cache":
        daemon_proc, sock, sock_dir = start_cache_daemon(cache_max, tj_env)
        try:
            commands = []
            for job in range(runtimes):
                start, count = partitions[job]
                env, cmd = worker_command(
                    kind,
                    job,
                    repeats,
                    text_len,
                    per,
                    start,
                    count,
                    files,
                    bins,
                    tj_env,
                    cache_socket=sock,
                )
                commands.append((job, cmd))
            base = concurrent_run(commands, expected, label, env=tj_env)
            stats_p = run([TJ, "--cache-stats", sock], env=tj_env, timeout=30)
            if stats_p.returncode != 0:
                raise RuntimeError(f"cache-stats failed: {stats_p.stderr}")
            cache_stats = json.loads(stats_p.stdout)
            if (
                cache_stats["misses"] != 1
                or cache_stats["compiles"] != 1
                or cache_stats["hits"] != max(0, runtimes - 1)
                or cache_stats["entries"] != 1
            ):
                raise RuntimeError(
                    "shared cache was not used as expected: "
                    f"{cache_stats} want misses=1 compiles=1 "
                    f"hits={runtimes - 1} entries=1"
                )
            sample_p = run(
                [
                    TJ,
                    "--cache-socket",
                    sock,
                    "--json",
                    "--jit-threshold",
                    "4",
                    files["tinyjit_worker"],
                    "--arg",
                    "0",
                    "--arg",
                    str(repeats),
                    "--arg",
                    str(text_len),
                    "--arg",
                    str(per),
                    "--arg",
                    str(partitions[0][0]),
                    "--arg",
                    str(partitions[0][1]),
                ],
                env=tj_env,
                timeout=120,
            )
            if sample_p.returncode != 0:
                raise RuntimeError(f"TinyJIT sample failed: {sample_p.stderr}")
            if sample_p.stdout.strip() != expected[0]:
                raise RuntimeError(
                    f"TinyJIT cache sample output mismatch: {sample_p.stdout!r}"
                )
            lines = [
                ln
                for ln in sample_p.stderr.splitlines()
                if ln.strip().startswith("{")
            ]
            runtime = json.loads(lines[-1]) if lines else None
        finally:
            daemon_ru = stop_cache_daemon(daemon_proc, sock_dir)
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
        commands = []
        for job in range(runtimes):
            start, count = partitions[job]
            _env, cmd = worker_command(
                kind,
                job,
                repeats,
                text_len,
                per,
                start,
                count,
                files,
                bins,
                tj_env,
            )
            commands.append((job, cmd))
        if kind == "tinyjit":
            env = tj_env
        elif kind == "python":
            env = os.environ.copy()
            env["PYTHONDONTWRITEBYTECODE"] = "1"
        else:
            env = None
        base = concurrent_run(commands, expected, label, env=env)
        if kind == "tinyjit":
            sample_p = run(
                [
                    TJ,
                    "--json",
                    "--jit-threshold",
                    "4",
                    files["tinyjit_worker"],
                    "--arg",
                    "0",
                    "--arg",
                    str(repeats),
                    "--arg",
                    str(text_len),
                    "--arg",
                    str(per),
                    "--arg",
                    str(partitions[0][0]),
                    "--arg",
                    str(partitions[0][1]),
                ],
                env=tj_env,
                timeout=120,
            )
            if sample_p.returncode == 0:
                lines = [
                    ln
                    for ln in sample_p.stderr.splitlines()
                    if ln.strip().startswith("{")
                ]
                extra["runtime"] = json.loads(lines[-1]) if lines else None
    return base, extra


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--functions", type=int, default=500)
    ap.add_argument("--runtimes", "--jobs", dest="runtimes", type=int, default=100)
    ap.add_argument("--per-runtime", type=int, default=0)
    ap.add_argument("--repeats", type=int, default=2)
    ap.add_argument("--text-len", type=int, default=131072)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument(
        "--languages",
        default="all",
        help="comma list: c,rust,go,python,bun,node,lua,luajit,tinyjit,tinyjit-cache",
    )
    ap.add_argument("--cache-max-bytes", type=int, default=64 * 1024 * 1024)
    ap.add_argument("--json-out", default="")
    ap.add_argument(
        "--exact-partition",
        action="store_true",
        help="split all functions exactly across runtimes (first jobs get ceil/floor)",
    )
    ap.add_argument(
        "--precompile-python",
        action="store_true",
        help="precompile generated Python package to .pyc (standard packaged form)",
    )
    ap.add_argument(
        "--precompile-lua",
        action="store_true",
        help="precompile Lua package with luac / luajit -b",
    )
    args = ap.parse_args()
    if args.functions < 1 or args.runtimes < 1 or args.repeats < 1 or args.text_len < 1 or args.runs < 1:
        ap.error("functions/runtimes/repeats/text-len/runs must be positive")
    per = args.per_runtime
    if per == 0:
        per = max(1, (args.functions + args.runtimes - 1) // args.runtimes)
    args.per_runtime = per
    if args.exact_partition:
        partitions = []
        for job in range(args.runtimes):
            start = (job * args.functions) // args.runtimes
            end = ((job + 1) * args.functions) // args.runtimes
            partitions.append((start, end - start))
    else:
        partitions = [(job * per, per) for job in range(args.runtimes)]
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

    build_dir = tempfile.mkdtemp(prefix="tj-kmp500-")
    try:
        files = generate_packages(build_dir, args.functions)
        bins, build_stats = build_ports(
            files,
            build_dir,
            selected,
            precompile_python=args.precompile_python,
            precompile_lua=args.precompile_lua,
        )
        covered = sorted(
            {
                (start + k) % args.functions
                for start, count in partitions
                for k in range(count)
            }
        )
        coverage = len(covered)
        if coverage < args.functions:
            print(
                f"note: {coverage}/{args.functions} functions are hot-called; "
                f"all {args.functions} are loaded by every package/runtime",
                file=sys.stderr,
            )

        # C reference outputs (also validates all package function salts).
        expected = {}
        for job in range(args.runtimes):
            start, count = partitions[job]
            p = run(
                [
                    bins["c"],
                    str(job),
                    str(args.repeats),
                    str(args.text_len),
                    str(per),
                    str(start),
                    str(count),
                ],
                timeout=120,
            )
            if p.returncode != 0:
                raise RuntimeError(
                    f"C reference failed job {job}: {p.stdout} {p.stderr}"
                )
            expected[job] = p.stdout.strip()

        tj_env = os.environ.copy()
        tj_path_old = tj_env.get("TJ_PATH", "")
        tj_path_new = files["tinyjit_pkg"].rsplit("/", 1)[0]
        tj_env["TJ_PATH"] = (
            tj_path_new + (":" + tj_path_old if tj_path_old else "")
        )

        pkg_sizes = {
            "tinyjit_pkg_source_bytes": os.path.getsize(files["tinyjit_pkg"]),
            "tinyjit_worker_source_bytes": os.path.getsize(
                files["tinyjit_worker"]
            ),
            "c_pkg_source_bytes": os.path.getsize(files["c_pkg"]),
            "c_binary_bytes": os.path.getsize(bins["c"]),
            "rust_pkg_source_bytes": os.path.getsize(files["rust_pkg"]),
            "rust_binary_bytes": os.path.getsize(bins["rust"])
            if "rust" in bins
            else 0,
            "go_pkg_source_bytes": os.path.getsize(files["go_pkg"]),
            "go_binary_bytes": os.path.getsize(bins["go"])
            if "go" in bins
            else 0,
            "python_pkg_source_bytes": os.path.getsize(files["python_pkg"]),
            "js_pkg_source_bytes": os.path.getsize(files["js_pkg"]),
            "lua_pkg_source_bytes": os.path.getsize(files["lua_pkg"]),
        }
        if "lua_bytecode" in files:
            pkg_sizes["lua_bytecode_bytes"] = os.path.getsize(
                files["lua_bytecode"]
            )
        if "luajit_bytecode" in files:
            pkg_sizes["luajit_bytecode_bytes"] = os.path.getsize(
                files["luajit_bytecode"]
            )
        if args.precompile_python:
            pyc_glob = os.path.join(
                os.path.dirname(files["python_pkg"]), "__pycache__"
            )
            if os.path.isdir(pyc_glob):
                pycs = [
                    os.path.join(pyc_glob, n)
                    for n in os.listdir(pyc_glob)
                    if n.startswith("kmp500_pkg")
                ]
                if pycs:
                    pkg_sizes["python_pyc_bytes"] = os.path.getsize(pycs[0])

        print(
            f"KMP package benchmark: functions={args.functions} "
            f"runtimes={args.runtimes} per_runtime={per} "
            f"exact_partition={args.exact_partition} "
            f"coverage={coverage}/{args.functions} repeats={args.repeats} "
            f"text_len={args.text_len} runs={args.runs} "
            f"host={platform.machine()} cpus={os.cpu_count()}"
        )
        print(
            "package sizes: "
            + ", ".join(f"{k}={v}B" for k, v in pkg_sizes.items())
        )
        if build_stats:
            print("compile costs (included in Total CPU/Memory):")
            for kind, st in build_stats.items():
                print(
                    f"  {kind:<4} wall={st['wall_s']:.3f}s "
                    f"cpu={st['cpu_s']:.3f}s "
                    f"rss={st['max_rss_bytes'] / 1048576:.2f}MB"
                )
        results = {kind: [] for kind, _ in usable}
        extras = {kind: [] for kind, _ in usable}
        for run_idx in range(args.runs):
            print(f"\n=== run {run_idx + 1}/{args.runs} ===", flush=True)
            for kind, label in usable:
                res, extra = run_target(
                    kind,
                    label,
                    args.runtimes,
                    args.repeats,
                    args.text_len,
                    per,
                    partitions,
                    expected,
                    files,
                    bins,
                    tj_env,
                    args.cache_max_bytes,
                )
                results[kind].append(res)
                extras[kind].append(extra)
                print(
                    f"{label:<26} wall {res['wall_s']:7.3f}s "
                    f"cpu {res['cpu_s']:8.3f}s "
                    f"rss_sum {res['rss_sum_bytes'] / 1048576:8.1f}MB "
                    f"rss_max {res['rss_max_bytes'] / 1048576:6.1f}MB",
                    flush=True,
                )
    finally:
        shutil.rmtree(build_dir, ignore_errors=True)

    def med(vals):
        return statistics.median(vals)

    summary = {}
    print(
        "\n=== Summary (median of runtime runs; compiled build cost included in Total) ==="
    )
    print(
        f"{'implementation':<26} {'comp_s':>7} {'c_cpu':>7} {'c_MB':>7} "
        f"{'run_s':>7} {'r_cpu':>8} {'30RSS':>9} {'tot_s':>7} "
        f"{'t_cpu':>8} {'tot_MB':>9} {'maxMB':>7} {'medMB':>7}"
    )
    print("-" * 126)
    for kind, label in usable:
        rs = results[kind]
        wall = med([r["wall_s"] for r in rs])
        cpu = med([r["cpu_s"] for r in rs])
        rss_sum = med([r["rss_sum_bytes"] for r in rs]) / 1048576.0
        rss_max = med([r["rss_max_bytes"] for r in rs]) / 1048576.0
        rss_med = med([r["rss_median_bytes"] for r in rs]) / 1048576.0
        b = build_stats.get(kind)
        compile_wall = b["wall_s"] if b else 0.0
        compile_cpu = b["cpu_s"] if b else 0.0
        compile_rss = (b["max_rss_bytes"] / 1048576.0) if b else 0.0
        total_wall = compile_wall + wall
        total_cpu = compile_cpu + cpu
        total_mem = compile_rss + rss_sum
        summary[kind] = {
            "label": label,
            "wall_s": wall,
            "cpu_s": cpu,
            "compile_wall_s": compile_wall,
            "compile_cpu_s": compile_cpu,
            "compile_rss_mb": compile_rss,
            "total_wall_s": total_wall,
            "total_cpu_s": total_cpu,
            "total_mem_mb": total_mem,
            "cpu_per_runtime_ms": cpu * 1000.0 / args.runtimes,
            "rss_sum_mb": rss_sum,
            "rss_max_mb": rss_max,
            "rss_median_mb": rss_med,
            "extras": extras[kind],
        }
        print(
            f"{label:<26} {compile_wall:7.3f} {compile_cpu:7.3f} "
            f"{compile_rss:7.2f} {wall:7.3f} {cpu:8.3f} "
            f"{rss_sum:9.2f} {total_wall:7.3f} {total_cpu:8.3f} "
            f"{total_mem:9.2f} {rss_max:7.2f} {rss_med:7.2f}"
        )

    if "tinyjit-cache" in summary:
        st = summary["tinyjit-cache"]["extras"][0]
        cs = st.get("cache_stats") or {}
        print("\nTinyJIT shared cache+JIT daemon:")
        print(
            f"  artifact cache: misses={cs.get('misses')} hits={cs.get('hits')} "
            f"compiles={cs.get('compiles')} entries={cs.get('entries')} "
            f"bytes={cs.get('bytes')}"
        )
        print(
            f"  daemon CPU={st.get('daemon_cpu_s', 0):.3f}s "
            f"RSS={st.get('daemon_rss_bytes', 0) / 1048576:.2f} MB"
        )
        rt = st.get("runtime")
        if rt:
            print(
                "  sample runtime (job 0): "
                f"program={rt['program']['used_bytes']}B "
                f"heap={rt['heap']['capacity_bytes']}B "
                f"stack={rt['stack']['capacity_bytes']}B "
                f"jit_code={rt['jit']['code_bytes']}B "
                f"jit_map={rt['jit']['mapped_bytes']}B "
                f"jit_funcs={rt['jit']['funcs_jit']}/{rt['jit']['funcs_total']} "
                f"tracked={rt['totals']['tracked_allocation_bytes']}B"
            )

    if "c" in summary and "tinyjit-cache" in summary:
        c = summary["c"]
        t = summary["tinyjit-cache"]
        print(
            f"\nTinyJIT shared cache+JIT vs C "
            f"({args.runtimes} CLI runtimes; C includes compile cost):"
        )
        print(
            f"  total wall: TinyJIT {t['total_wall_s']:.3f}s vs C {c['total_wall_s']:.3f}s "
            f"({t['total_wall_s'] / c['total_wall_s']:.2f}x)"
        )
        print(
            f"  total CPU : TinyJIT {t['total_cpu_s']:.3f}s vs C {c['total_cpu_s']:.3f}s "
            f"({t['total_cpu_s'] / c['total_cpu_s']:.2f}x)"
        )
        print(
            f"  30-run RSS: TinyJIT {t['rss_sum_mb']:.1f}MB vs C {c['rss_sum_mb']:.1f}MB "
            f"({t['rss_sum_mb'] / c['rss_sum_mb']:.2f}x; shared pages counted per process)"
        )
        print(
            f"  total mem : TinyJIT {t['total_mem_mb']:.1f}MB vs C {c['total_mem_mb']:.1f}MB "
            f"(compile RSS + 30-run sum RSS)"
        )

    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8") as f:
            json.dump(
                {
                    "config": vars(args),
                    "pkg_sizes": pkg_sizes,
                    "build_stats": build_stats,
                    "summary": summary,
                    "all_runs": results,
                },
                f,
                indent=2,
            )
    return 0


if __name__ == "__main__":
    sys.exit(main())
