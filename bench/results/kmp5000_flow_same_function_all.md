# KMP-5000 whole-flow same-function — all languages + TinyJIT all-optimizations

## Configuration

- 5000-function KMP package, 30 concurrent runtimes, 166/167 calls per
  runtime (5000 total `kmp_000` calls), repeats 1, text length 4096
- Workload: `same-function`
- Baseline languages (`c/rust/go/bun/node/lua/luajit/python/zig`) are from
  `kmp5000_flow_same_function.json`.
- TinyJIT row is from `kmp5000_flow_same_function_tinyjit.json`:
  full optimization mode (`--cache-socket`, lazy ARM64 JIT, Scheme C shared
  native code + shared STPK, module artifact cache + singleflight, sparse
  runtime/feedback tables, compact AST, fast local-daemon verification).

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
| **TinyJIT shared cache+JIT** | **0.340** | **0.942** | **0.031** | **0.028** | **0.214** | **98.06** | **62.17** | **123.19** | **4.11** | **53.92** |

## TinyJIT details

```text
artifact cache: misses=1 hits=29 compiles=1 entries=1 bytes=3,511,280
JIT code cache: hits=87 misses=4 puts=4 evictions=0 entries=4 bytes=50,504
daemon CPU=0.214 s; wait4 daemon RSS=53.92 MiB
flow wall=0.340 s; CPU_tot=0.942 s; peakMem=98.06 MiB;
avgConcM=62.17 MiB; totMem=123.19 MiB
```

TinyJIT is fastest on CPU total (0.942 s) and total process memory
(123.19 MiB); its peak/avg concurrent memory is second only to LuaJIT
(98.06/62.17 MiB vs 46.88/14.01 MiB), and its wall is second only to LuaJIT
(0.340 s vs 0.236 s; the remaining difference is dominated by the one-time
5000-function package compile in the daemon before clients run).
Compared with C it uses ~20.0x less CPU and ~17.6x lower total process memory.
