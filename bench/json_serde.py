#!/usr/bin/env python3
"""Run the PLB json-serde benchmark on TinyJIT and compare available runtimes."""

import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TJ = os.path.join(ROOT, "tj")

EXPECTED = {
    ("sample", 10): (
        "9f8a9edb47ee2f885325cdc8a18591f4",
        "80bf2dee6461725c8200bfced3c695b7",
    ),
    ("canada", 3): (
        "07fd9a46e2a508c189b6657d6576431c",
        "8ba0fc0ddba86f9a3b96c91b6f0ce143",
    ),
    ("sample", 5000): (
        "9f8a9edb47ee2f885325cdc8a18591f4",
        "8b2170ba3225c420a89f0a8baeb45d19",
    ),
    ("canada", 15): (
        "07fd9a46e2a508c189b6657d6576431c",
        "52787d05e9398dc8a207d2eef7d3c0d5",
    ),
}


def parse_time_output(stderr):
    wall = None
    rss = None
    for line in stderr.splitlines():
        parts = line.split()
        if (
            len(parts) >= 2
            and parts[1] == "real"
            and parts[0].replace(".", "", 1).isdigit()
        ):
            wall = float(parts[0])
        if (
            len(parts) >= 3
            and parts[1] == "maximum"
            and parts[2] == "resident"
        ):
            rss = int(parts[0])  # bytes on macOS
        if "Maximum resident set size (kbytes)" in line and parts:
            try:
                rss = int(parts[0]) * 1024
            except ValueError:
                pass
    if wall is None:
        m = re.search(
            r"Elapsed \(wall clock\) time.*:\s*([0-9:.]+)", stderr
        )
        if m:
            wall = 0.0
            for field in m.group(1).split(":"):
                wall = wall * 60.0 + float(field)
    return wall, rss


def run_timed(cmd, cwd, timeout=180):
    if sys.platform == "darwin":
        time_cmd = ["/usr/bin/time", "-l"]
    else:
        time_cmd = ["/usr/bin/time", "-v"]
    p = subprocess.run(
        time_cmd + cmd,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )
    wall, rss = parse_time_output(p.stderr)
    if p.returncode != 0:
        raise RuntimeError(
            f"command failed ({p.returncode}): {' '.join(cmd)}\n"
            f"{p.stderr[-800:]}"
        )
    if wall is None or rss is None:
        raise RuntimeError(f"cannot parse time output:\n{p.stderr}")
    return p.stdout, wall, rss


def run_stats(data_dir, name, n):
    p = subprocess.run(
        [
            TJ,
            "--json",
            "--str-arg",
            os.path.join(data_dir, name),
            "--arg",
            str(n),
            os.path.join("bench", "json_serde.tj"),
        ],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=180,
    )
    if p.returncode != 0:
        raise RuntimeError(p.stderr)
    return json.loads(p.stderr)


def check_output(name, n, stdout, source):
    lines = [line.strip() for line in stdout.strip().splitlines()]
    expected = list(EXPECTED[(name, n)])
    if lines != expected:
        raise RuntimeError(
            f"{source} output mismatch for {name} {n}: "
            f"got {lines!r}, expected {expected!r}"
        )


def build_go(data_dir, tmpdir):
    if not shutil.which("go") or not os.path.exists(
        os.path.join(data_dir, "1.go")
    ):
        return None
    out = os.path.join(tmpdir, "go_json_serde")
    p = subprocess.run(
        ["go", "build", "-o", out, "1.go"],
        cwd=data_dir,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=180,
    )
    if p.returncode != 0:
        print(f"warning: cannot build Go reference: {p.stderr[-300:]}",
              file=sys.stderr)
        return None
    return out


def discover_runtimes(data_dir, tmpdir):
    runtimes = []
    if shutil.which("node") and os.path.exists(os.path.join(data_dir, "1.js")):
        runtimes.append(("Node.js", ["node", "1.js"]))
    if shutil.which("bun") and os.path.exists(os.path.join(data_dir, "1.js")):
        runtimes.append(("Bun", ["bun", "1.js"]))
    if shutil.which("deno") and os.path.exists(os.path.join(data_dir, "1.ts")):
        runtimes.append(
            ("Deno", ["deno", "run", "--allow-read", "1.ts"])
        )
    if shutil.which("python3") and os.path.exists(
        os.path.join(data_dir, "1.py")
    ):
        runtimes.append(("Python", ["python3", "1.py"]))
    go_bin = build_go(data_dir, tmpdir)
    if go_bin:
        runtimes.append(("Go", [go_bin]))
    if shutil.which("ruby") and os.path.exists(os.path.join(data_dir, "1.rb")):
        runtimes.append(("Ruby", ["ruby", "1.rb"]))
    rust_bin = os.environ.get(
        "PLB_RUST_BIN",
        os.path.join(
            data_dir, "rust", "target", "release", "json_serde_bench"
        ),
    )
    if os.path.exists(rust_bin):
        runtimes.append(("Rust", [rust_bin]))
    return runtimes


def bench_one(label, cmd, cwd, name, n, reps):
    times = []
    rss_values = []
    for _ in range(reps):
        out, wall, rss = run_timed(cmd, cwd)
        check_output(name, n, out, label)
        times.append(wall)
        rss_values.append(rss)
    return (
        min(times) * 1000.0,
        statistics.median(times) * 1000.0,
        max(rss_values),
    )


def main():
    if not os.path.exists(TJ):
        print("tj not found; run `make` first", file=sys.stderr)
        return 2
    data_dir = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.environ.get("PLB_JSON_DIR", "/tmp/plb_json")
    )
    data_dir = os.path.abspath(data_dir)
    for name in ("sample.json", "canada.json"):
        if not os.path.exists(os.path.join(data_dir, name)):
            print(
                f"missing {name} in {data_dir}; download the PLB json-serde "
                "data files first",
                file=sys.stderr,
            )
            return 2

    # Official unit tests.
    for name, n in (("sample", 10), ("canada", 3)):
        for mode, extra in (("jit", []), ("interp", ["--no-jit"])):
            out, _, _ = run_timed(
                [
                    TJ,
                    *extra,
                    "--str-arg",
                    os.path.join(data_dir, name),
                    "--arg",
                    str(n),
                    os.path.join("bench", "json_serde.tj"),
                ],
                ROOT,
            )
            check_output(name, n, out, f"TinyJIT {mode}")
    print("official unit tests: sample 10, canada 3 — ok")

    print(
        f"TinyJIT json-serde benchmark — {platform.machine()} / "
        f"{platform.platform()}"
    )
    print(f"data: {data_dir}")
    print(
        "Protocol: PLB json-serde; 3 runs each; best wall time + max peak "
        "RSS; outputs verified against reference MD5.\n"
    )

    header = (
        f"{'input':>12} {'mode':<8} {'best ms':>9} {'median ms':>10} "
        f"{'peak RSS':>10}"
    )
    print(header)
    print("-" * len(header))
    tinyjit_rows = {}
    for name, n in (("sample", 5000), ("canada", 15)):
        label = f"{name} {n}"
        for mode, extra in (("jit", []), ("interp", ["--no-jit"])):
            cmd = [
                TJ,
                *extra,
                "--str-arg",
                os.path.join(data_dir, name),
                "--arg",
                str(n),
                os.path.join("bench", "json_serde.tj"),
            ]
            best, median, rss = bench_one(
                f"TinyJIT {mode}", cmd, ROOT, name, n, 3
            )
            tinyjit_rows[(label, mode)] = (best, median, rss)
            print(
                f"{label:>12} {mode:<8} {best:9.1f} {median:10.1f} "
                f"{rss / 1e6:9.1f}M"
            )

    with tempfile.TemporaryDirectory(
        prefix="tinyjit-json-serde."
    ) as tmpdir:
        runtimes = discover_runtimes(data_dir, tmpdir)
        if runtimes:
            print("\nCross-language comparison (official PLB sources, same host):")
            header = (
                f"{'language':<10} {'input':>12} {'best ms':>9} "
                f"{'median ms':>10} {'peak RSS':>10}"
            )
            print(header)
            print("-" * len(header))
            for name, n in (("sample", 5000), ("canada", 15)):
                label = f"{name} {n}"
                best, median, rss = tinyjit_rows[(label, "jit")]
                print(
                    f"{'TinyJIT':<10} {label:>12} {best:9.1f} "
                    f"{median:10.1f} {rss / 1e6:9.1f}M"
                )
                for lang, base_cmd in runtimes:
                    cmd = [*base_cmd, name, str(n)]
                    try:
                        best, median, rss = bench_one(
                            lang, cmd, data_dir, name, n, 3
                        )
                    except Exception as exc:
                        print(
                            f"warning: skipping {lang} {label}: {exc}",
                            file=sys.stderr,
                        )
                        continue
                    print(
                        f"{lang:<10} {label:>12} {best:9.1f} "
                        f"{median:10.1f} {rss / 1e6:9.1f}M"
                    )

    for name, n in (("sample", 5000), ("canada", 15)):
        st = run_stats(data_dir, name, n)
        h = st["heap"]
        j = st["jit"]
        print(
            f"\n{name} {n} TinyJIT internals: native={j['code_bytes']} B, "
            f"heap peak={h['peak_capacity_bytes']} B, "
            f"GCs={h['gc_count']}, aux peak={h['gc_aux_peak_bytes']} B, "
            f"stack peak={st['stack']['peak_bytes']} B"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
