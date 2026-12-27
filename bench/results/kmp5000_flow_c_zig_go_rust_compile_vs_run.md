# C / Zig / Go / Rust compile-vs-run breakdown

KMP-5000 whole-flow same-function benchmark: 5000-function package,
30 concurrent tasks, 166/167 calls per task, repeats 1, text length 4096.

`run_only` = 30 already-built task binaries executed concurrently with no
compiler processes active (pure run-only phase). `compile + run` = full
flow including package build and 30 task compile/link.

## CPU (seconds)

| Language | package build | 30 task compile | compile total | run only | compile + run |
| --- | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 14.414 | 3.473 | 17.887 | **0.122** | **18.056** |
| Zig 0.15.2 | 19.472 | 8.005 | 27.477 | **0.117** | **27.647** |
| Rust (rustc -O) | 41.841 | 8.209 | 50.050 | **0.122** | **50.247** |
| Go 1.22.4 | 6.196 | 157.196 | 163.393 | **0.163** | **163.636** |

## Memory (MiB)

| Language | compile RSS sum | run-only total mem | compile+run total mem | compile+run peak conc. | run-only max process RSS |
| --- | ---: | ---: | ---: | ---: | ---: |
| C (clang -O3) | 2,138.02 | **40.30** | **2,178.36** | 939.28 | 1.36 |
| Zig 0.15.2 | 4,856.97 | **41.92** | **4,898.91** | 2,950.67 | 1.41 |
| Rust (rustc -O) | 4,927.39 | **45.28** | **4,972.69** | 4,658.11 | 1.52 |
| Go 1.22.4 | 7,302.89 | **107.11** | **7,412.56** | 6,944.34 | 3.69 |

## Compile + run vs run-only multiples

| Language | compile+run / run-only CPU | compile+run / run-only memory |
| --- | ---: | ---: |
| C (clang -O3) | **148.1x** | **54.1x** |
| Zig 0.15.2 | **235.5x** | **116.9x** |
| Rust (rustc -O) | **411.1x** | **109.8x** |
| Go 1.22.4 | **1001.5x** | **69.2x** |

## Observations

- Run-only CPU is tiny for all four languages: 0.117–0.163 s total for 30 concurrent processes.
- Run-only total memory is 40.30–107.11 MiB; compile+run total memory is dominated by compiler RSS.
- Compile + run costs 148x–1002x the run-only CPU and 54x–117x the run-only total memory.
- TinyJIT full-flow reference: 0.942 s CPU, 123.19 MiB total memory, 98.06 MiB peak concurrent memory.
