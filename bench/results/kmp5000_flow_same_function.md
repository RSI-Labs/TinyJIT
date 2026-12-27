# KMP-5000 whole-flow benchmark — same-function (C/Rust/Go/Bun/Node/Lua/LuaJIT/Python/Zig)

## Configuration

- Functions per package: **5000** (`kmp_000` … `kmp_4999`)
- Runtimes: **30** concurrent compile/link/run pipelines
- Per-runtime calls: 166/167 (30 clients total 5000 `kmp_000` calls)
- Repeats: 1; text length: 4096 bytes
- Workload: `same-function` (all clients call `kmp_000` with distinct inputs)
- TinyJIT is intentionally not part of this baseline run.
- Raw data: [kmp5000_flow_same_function.json](kmp5000_flow_same_function.json)
- CSV: [kmp5000_flow_same_function.csv](kmp5000_flow_same_function.csv)

## Results

| Implementation | wall (s) | CPU total (s) | CPU avg/task (s) | CPU maxT (s) | CPU maxP (s) | peakMem (MiB) | avgConcM (MiB) | totalMem (MiB) | avgM/task (MiB) | maxProcM (MiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 21.500 | 18.826 | 0.628 | 0.143 | 15.060 | 1232.84 | 283.46 | 2167.56 | 72.25 | 742.47 |
| Rust (rustc -O) | 49.008 | 50.861 | 1.695 | 0.334 | 41.869 | 4200.27 | 708.75 | 4951.25 | 165.04 | 1277.38 |
| Go 1.22.4 | 28.672 | 163.808 | 5.460 | 6.408 | 6.399 | 6891.61 | 2772.35 | 7268.33 | 242.28 | 366.73 |
| Bun 1.1.21 | 0.423 | 2.321 | 0.077 | 0.089 | 0.089 | 999.88 | 558.90 | 1309.89 | 43.66 | 46.19 |
| Node.js 24.8.0 | 0.411 | 3.071 | 0.102 | 0.116 | 0.116 | 1581.56 | 871.72 | 1845.25 | 61.51 | 61.91 |
| Lua 5.4.6 (source) | 0.385 | 2.973 | 0.099 | 0.106 | 0.106 | 189.16 | 116.44 | 290.91 | 9.70 | 9.86 |
| LuaJIT 2.1 (source) | 0.236 | 1.422 | 0.047 | 0.057 | 0.057 | 46.88 | 14.01 | 223.28 | 7.44 | 7.56 |
| Python 3.12 (source) | 6.742 | 36.141 | 1.205 | 1.276 | 1.276 | 8836.42 | 5969.96 | 9255.56 | 308.52 | 328.56 |
| Zig 0.15.2 | 25.952 | 27.432 | 0.914 | 0.324 | 19.015 | 2996.91 | 548.42 | 5373.52 | 179.12 | 1257.70 |

## Rankings

### wall

LuaJIT 0.236 s < Lua 0.385 s < Node.js 0.411 s < Bun 0.423 s < Python
6.742 s < C 21.500 s < Zig 25.952 s < Go 28.672 s < Rust 49.008 s

### CPU total

LuaJIT 1.422 s < Bun 2.321 s < Lua 2.973 s < Node.js 3.071 s < C
18.826 s < Zig 27.432 s < Python 36.141 s < Rust 50.861 s < Go 163.808 s

### peak concurrent memory

LuaJIT 46.88 MiB < Lua 189.16 MiB < Bun 999.88 MiB < C 1232.84 MiB <
Node.js 1581.56 MiB < Zig 2996.91 MiB < Rust 4200.27 MiB < Go 6891.61 MiB
< Python 8836.42 MiB

### total process RSS sum

LuaJIT 223.28 MiB < Lua 290.91 MiB < Bun 1309.89 MiB < Node.js 1845.25 MiB
< C 2167.56 MiB < Rust 4951.25 MiB < Zig 5373.52 MiB < Go 7268.33 MiB
< Python 9255.56 MiB

## Notes

- C/Rust/Go/Zig build the 5000-function package once as a reusable object,
  rlib, package or static archive, then compile/link/run 30 distinct task
  programs concurrently. All package and task compile CPU/time/RSS are included.
- Bun/Node/Lua/LuaJIT/Python load the full source package in each of the 30
  runtime processes; LuaJIT/Lua/Python use source only (no precompiled
  `.ljbc`/`luac`/`.pyc`).
- `peakMem` is the sampled sum of RSS across active processes (shared pages are
  counted per process); `totalMem` is the sum of each process's peak RSS.
- Environment: Apple M1 Pro (10 CPU cores), macOS 26.5 (25F71), arm64;
  C clang 17.0.0, Rust 1.101.0-nightly, Go 1.22.4, Zig 0.15.2, Bun 1.1.21,
  Node.js 24.8.0, Lua 5.4.6, LuaJIT 2.1.1795877850, Python 3.12.6.
