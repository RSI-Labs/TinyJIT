#!/usr/bin/env python3
"""Generate the TinyJIT Advantage Benchmark report data and chart.

Underlying benchmark: KMP-5000 whole-flow same-function from
bench/kmp5000_flow.py (5000-function package, 30 concurrent clients, each
client executes 166/167 calls to kmp_000, full package build/load + compile +
run flow).

Reads:
  bench/results/kmp5000_flow_same_function.json
  bench/results/kmp5000_flow_same_function_tinyjit.json
  bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json

Writes:
  bench/results/tinyjit_advantage_kmp5000_flow.json
  bench/results/tinyjit_advantage_kmp5000_flow.csv
  bench/results/tinyjit_advantage_kmp5000_flow.md
  bench/TINYJIT_ADVANTAGE.png
  bench/TINYJIT_ADVANTAGE.svg
  bench/results/tinyjit_advantage_compile_vs_run.json
  bench/results/tinyjit_advantage_compile_vs_run.csv
  bench/results/tinyjit_advantage_compile_vs_run.md
  bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.csv
  bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.md
  bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png
  bench/TINYJIT_ADVANTAGE_COMPILE_VS_RUN.svg
"""

import argparse
import csv
import json
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RESULTS = os.path.join(ROOT, "bench", "results")
DEFAULT_BASELINE = os.path.join(RESULTS, "kmp5000_flow_same_function.json")
DEFAULT_TINYJIT = os.path.join(RESULTS, "kmp5000_flow_same_function_tinyjit.json")
DEFAULT_BREAKDOWN = os.path.join(
    RESULTS, "kmp5000_flow_c_zig_go_rust_compile_vs_run.json"
)
DEFAULT_PNG = os.path.join(ROOT, "bench", "TINYJIT_ADVANTAGE.png")
DEFAULT_SVG = os.path.join(ROOT, "bench", "TINYJIT_ADVANTAGE.svg")
DEFAULT_CV_PNG = os.path.join(
    ROOT, "bench", "TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png"
)
DEFAULT_CV_SVG = os.path.join(
    ROOT, "bench", "TINYJIT_ADVANTAGE_COMPILE_VS_RUN.svg"
)

MIB = 1024.0 * 1024.0

ORDER = ["c", "rust", "go", "zig", "bun", "node", "lua", "luajit", "python"]
CV_ORDER = ["c", "zig", "rust", "go"]
LABELS = {
    "c": "C (clang -O3)",
    "rust": "Rust (rustc -O)",
    "go": "Go 1.22.4",
    "zig": "Zig 0.15.2",
    "bun": "Bun 1.1.21",
    "node": "Node.js 24.8.0",
    "lua": "Lua 5.4.6 (source)",
    "luajit": "LuaJIT 2.1 (source)",
    "python": "Python 3.12 (source)",
}
TINY_LABEL = "TinyJIT shared cache+JIT"
TINY_KEY = "tinyjit"


def mib(value):
    return value / MIB


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline-json", default=DEFAULT_BASELINE)
    parser.add_argument("--tinyjit-json", default=DEFAULT_TINYJIT)
    parser.add_argument("--breakdown-json", default=DEFAULT_BREAKDOWN)
    parser.add_argument("--out-dir", default=RESULTS)
    parser.add_argument("--png", default=DEFAULT_PNG)
    parser.add_argument("--svg", default=DEFAULT_SVG)
    parser.add_argument("--compile-vs-run-png", default=DEFAULT_CV_PNG)
    parser.add_argument("--compile-vs-run-svg", default=DEFAULT_CV_SVG)
    return parser.parse_args()


def entry_from_summary(key, label, data):
    return {
        "key": key,
        "implementation": label,
        "flow_wall_s": data["flow_wall_s"],
        "total_cpu_s": data["total_cpu_s"],
        "avg_cpu_per_task_s": data["avg_cpu_per_task_s"],
        "max_task_cpu_s": data["max_task_cpu_s"],
        "max_process_cpu_s": data["max_process_cpu_s"],
        "peak_conc_mem_mib": mib(data["peak_conc_mem_bytes"]),
        "avg_conc_mem_mib": mib(data["avg_conc_mem_bytes"]),
        "total_mem_mib": mib(data["total_mem_sum_bytes"]),
        "avg_mem_per_task_mib": mib(data["avg_mem_per_task_bytes"]),
        "max_process_rss_mib": mib(data["max_process_rss_bytes"]),
    }


def load_data(baseline_path, tinyjit_path):
    with open(baseline_path, "r", encoding="utf-8") as f:
        baseline = json.load(f)
    with open(tinyjit_path, "r", encoding="utf-8") as f:
        tiny_raw = json.load(f)

    tiny_summary = tiny_raw["summary"]["tinyjit-cache"]
    tiny = entry_from_summary(TINY_KEY, TINY_LABEL, tiny_summary)
    tiny["cache"] = tiny_summary.get("extras", {})

    competitors = []
    for key in ORDER:
        if key not in baseline["summary"]:
            raise SystemExit(f"missing language {key!r} in {baseline_path}")
        competitors.append(
            entry_from_summary(key, LABELS[key], baseline["summary"][key])
        )

    return baseline["config"], tiny, competitors


def enrich_and_rank(tiny, competitors):
    all_rows = [tiny] + competitors

    for row in all_rows:
        row["cpu_advantage_x"] = row["total_cpu_s"] / tiny["total_cpu_s"]
        row["memory_advantage_x"] = row["total_mem_mib"] / tiny["total_mem_mib"]
        row["peak_mem_ratio_x"] = (
            row["peak_conc_mem_mib"] / tiny["peak_conc_mem_mib"]
        )
        row["wall_ratio_x"] = row["flow_wall_s"] / tiny["flow_wall_s"]
        row["cpu_reduction_pct"] = (
            1.0 - tiny["total_cpu_s"] / row["total_cpu_s"]
        ) * 100.0
        row["memory_reduction_pct"] = (
            1.0 - tiny["total_mem_mib"] / row["total_mem_mib"]
        ) * 100.0

    def add_ranks(metric, rank_field):
        ordered = sorted(all_rows, key=lambda r: r[metric])
        for i, row in enumerate(ordered, 1):
            row[rank_field] = i
        return ordered

    rankings = {
        "total_cpu_s": add_ranks("total_cpu_s", "rank_total_cpu"),
        "total_mem_mib": add_ranks("total_mem_mib", "rank_total_mem"),
        "peak_conc_mem_mib": add_ranks(
            "peak_conc_mem_mib", "rank_peak_conc_mem"
        ),
        "flow_wall_s": add_ranks("flow_wall_s", "rank_wall"),
    }
    return all_rows, rankings


def public_ranking(rows, value_field):
    return [
        {
            "rank": i,
            "implementation": row["implementation"],
            "key": row["key"],
            "value": row[value_field],
        }
        for i, row in enumerate(rows, 1)
    ]


def write_json(path, config, tiny, competitors, rankings):
    competitors_sorted_cpu = sorted(
        competitors, key=lambda r: r["total_cpu_s"]
    )
    competitors_sorted_mem = sorted(
        competitors, key=lambda r: r["total_mem_mib"]
    )
    payload = {
        "benchmark": {
            "name": "TinyJIT Advantage Benchmark — KMP-5000 whole-flow same-function",
            "description": (
                "5000-function KMP package, 30 concurrent clients, each executes "
                "166/167 calls to kmp_000 (5000 calls total), full package "
                "build/load + compile + run flow."
            ),
            "config": config,
            "metric_definitions": {
                "total_cpu_s": (
                    "user+sys CPU total for the entire flow (package build/load, "
                    "compile/link, run, TinyJIT daemon)"
                ),
                "total_mem_mib": (
                    "sum of peak RSS across all processes (MiB); shared pages are "
                    "counted per process, so this is an upper bound"
                ),
                "peak_conc_mem_mib": (
                    "maximum 5 ms-sampled sum of RSS of all active processes (MiB)"
                ),
                "flow_wall_s": "wall-clock makespan of the entire flow (s)",
            },
        },
        "tinyjit": tiny,
        "competitors": competitors_sorted_cpu,
        "competitors_sorted_by_memory": competitors_sorted_mem,
        "rankings": {
            "total_cpu_s": public_ranking(
                rankings["total_cpu_s"], "total_cpu_s"
            ),
            "total_mem_mib": public_ranking(
                rankings["total_mem_mib"], "total_mem_mib"
            ),
            "peak_conc_mem_mib": public_ranking(
                rankings["peak_conc_mem_mib"], "peak_conc_mem_mib"
            ),
            "flow_wall_s": public_ranking(
                rankings["flow_wall_s"], "flow_wall_s"
            ),
        },
        "summary": {
            "tinyjit_rank_total_cpu": tiny["rank_total_cpu"],
            "tinyjit_rank_total_mem": tiny["rank_total_mem"],
            "tinyjit_rank_peak_conc_mem": tiny["rank_peak_conc_mem"],
            "tinyjit_rank_wall": tiny["rank_wall"],
            "tinyjit_wins_total_cpu_vs": sum(
                1 for r in competitors if r["total_cpu_s"] > tiny["total_cpu_s"]
            ),
            "tinyjit_wins_total_mem_vs": sum(
                1 for r in competitors if r["total_mem_mib"] > tiny["total_mem_mib"]
            ),
            "tinyjit_wins_peak_mem_vs": sum(
                1
                for r in competitors
                if r["peak_conc_mem_mib"] > tiny["peak_conc_mem_mib"]
            ),
            "cpu_advantage_range_x": [
                min(r["cpu_advantage_x"] for r in competitors),
                max(r["cpu_advantage_x"] for r in competitors),
            ],
            "memory_advantage_range_x": [
                min(r["memory_advantage_x"] for r in competitors),
                max(r["memory_advantage_x"] for r in competitors),
            ],
        },
    }
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)
        f.write("\n")
    return payload


CSV_COLUMNS = [
    "implementation",
    "key",
    "rank_total_cpu",
    "rank_total_mem",
    "rank_peak_conc_mem",
    "rank_wall",
    "flow_wall_s",
    "total_cpu_s",
    "cpu_advantage_x_vs_tinyjit",
    "cpu_reduction_pct",
    "total_mem_mib",
    "memory_advantage_x_vs_tinyjit",
    "memory_reduction_pct",
    "peak_conc_mem_mib",
    "peak_mem_ratio_vs_tinyjit",
    "max_process_rss_mib",
    "avg_conc_mem_mib",
    "avg_mem_per_task_mib",
    "wall_ratio_vs_tinyjit",
]


def write_csv(path, all_rows):
    ordered = sorted(all_rows, key=lambda r: r["total_cpu_s"])
    with open(path, "w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=CSV_COLUMNS)
        writer.writeheader()
        for row in ordered:
            writer.writerow(
                {
                    "implementation": row["implementation"],
                    "key": row["key"],
                    "rank_total_cpu": row["rank_total_cpu"],
                    "rank_total_mem": row["rank_total_mem"],
                    "rank_peak_conc_mem": row["rank_peak_conc_mem"],
                    "rank_wall": row["rank_wall"],
                    "flow_wall_s": f"{row['flow_wall_s']:.6f}",
                    "total_cpu_s": f"{row['total_cpu_s']:.6f}",
                    "cpu_advantage_x_vs_tinyjit": f"{row['cpu_advantage_x']:.4f}",
                    "cpu_reduction_pct": f"{row['cpu_reduction_pct']:.2f}",
                    "total_mem_mib": f"{row['total_mem_mib']:.4f}",
                    "memory_advantage_x_vs_tinyjit": (
                        f"{row['memory_advantage_x']:.4f}"
                    ),
                    "memory_reduction_pct": f"{row['memory_reduction_pct']:.2f}",
                    "peak_conc_mem_mib": f"{row['peak_conc_mem_mib']:.4f}",
                    "peak_mem_ratio_vs_tinyjit": f"{row['peak_mem_ratio_x']:.4f}",
                    "max_process_rss_mib": f"{row['max_process_rss_mib']:.4f}",
                    "avg_conc_mem_mib": f"{row['avg_conc_mem_mib']:.4f}",
                    "avg_mem_per_task_mib": f"{row['avg_mem_per_task_mib']:.4f}",
                    "wall_ratio_vs_tinyjit": f"{row['wall_ratio_x']:.4f}",
                }
            )


def write_markdown_table(path, tiny, competitors):
    by_cpu = sorted([tiny] + competitors, key=lambda r: r["total_cpu_s"])
    lines = [
        "# TinyJIT Advantage Benchmark — KMP-5000 whole-flow",
        "",
        "Generated by `bench/tinyjit_advantage.py` from",
        "`bench/results/kmp5000_flow_same_function.json` and",
        "`bench/results/kmp5000_flow_same_function_tinyjit.json`.",
        "",
        "All timings/memory on Apple M1 Pro (macOS 26.5 arm64), 2026-12-26.",
        "",
        "## Total CPU and memory ranking (lower is better)",
        "",
        "| Rank | Implementation | Total CPU (s) | CPU vs TinyJIT | Total memory (MiB) | Memory vs TinyJIT | Peak conc. memory (MiB) | Wall (s) |",
        "| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for i, row in enumerate(by_cpu, 1):
        name = f"**{row['implementation']}**" if row["key"] == TINY_KEY else row["implementation"]
        cpu_x = (
            "—"
            if row["key"] == TINY_KEY
            else f"{row['cpu_advantage_x']:.2f}x"
        )
        mem_x = (
            "—"
            if row["key"] == TINY_KEY
            else f"{row['memory_advantage_x']:.2f}x"
        )
        lines.append(
            f"| {i} | {name} | {row['total_cpu_s']:.3f} | {cpu_x} | "
            f"{row['total_mem_mib']:.2f} | {mem_x} | "
            f"{row['peak_conc_mem_mib']:.2f} | {row['flow_wall_s']:.3f} |"
        )
    lines += [
        "",
        "## One-by-one TinyJIT advantage (competitor / TinyJIT)",
        "",
        "| Competitor | CPU total (s) | TinyJIT CPU advantage | Total memory (MiB) | TinyJIT memory advantage | Peak conc. memory (MiB) | TinyJIT peak-memory ratio | Wall (s) |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in sorted(competitors, key=lambda r: r["memory_advantage_x"], reverse=True):
        lines.append(
            f"| {row['implementation']} | {row['total_cpu_s']:.3f} | "
            f"**{row['cpu_advantage_x']:.2f}x** | {row['total_mem_mib']:.2f} | "
            f"**{row['memory_advantage_x']:.2f}x** | "
            f"{row['peak_conc_mem_mib']:.2f} | {row['peak_mem_ratio_x']:.2f}x | "
            f"{row['flow_wall_s']:.3f} |"
        )
    lines += [
        "",
        "Notes:",
        "",
        f"- TinyJIT: **{tiny['total_cpu_s']:.3f} s CPU** (#{tiny['rank_total_cpu']} of 10), "
        f"**{tiny['total_mem_mib']:.2f} MiB total memory** (#{tiny['rank_total_mem']} of 10), "
        f"**{tiny['peak_conc_mem_mib']:.2f} MiB peak concurrent memory** "
        f"(#{tiny['rank_peak_conc_mem']} of 10), "
        f"**{tiny['flow_wall_s']:.3f} s wall** (#{tiny['rank_wall']} of 10).",
        "- `CPU advantage` / `memory advantage` = competitor / TinyJIT; > 1 means "
        "TinyJIT is better. Peak-memory ratio < 1 means the competitor has lower "
        "peak concurrent memory (LuaJIT: 46.88 vs 98.06 MiB).",
        "- Total memory is the sum of per-process peak RSS (`ru_maxrss`), which "
        "counts shared pages once per process and is therefore an upper bound.",
        "- Wall time is a separate metric: TinyJIT 0.340 s (#2), LuaJIT 0.236 s (#1).",
        "",
    ]
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


def draw_metric_panel(ax, rows, value_key, xlabel, title, badge, fmt, ticks):
    labels = [r["implementation"] for r in rows]
    values = [r[value_key] for r in rows]
    y = list(range(len(rows)))

    colors = []
    for row in rows:
        if row["key"] == TINY_KEY:
            colors.append("#0E9F8A")
        elif row["key"] in ("c", "rust", "go", "zig"):
            colors.append("#5C7898")
        elif row["key"] == "luajit":
            colors.append("#D9A15B")
        else:
            colors.append("#A7B4C2")

    bars = ax.barh(
        y,
        values,
        color=colors,
        height=0.62,
        edgecolor="white",
        linewidth=0.8,
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=10.5)
    ax.invert_yaxis()
    ax.set_xscale("log")
    ax.set_xlim(min(values) * 0.68, max(values) * 3.4)
    ax.set_xticks(ticks)
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.set_xlabel(xlabel, fontsize=10.5, labelpad=8)
    ax.set_title(title, fontsize=13.5, fontweight="bold", pad=12, loc="left")
    ax.grid(axis="x", color="#DDE3EA", linewidth=0.8, zorder=0)
    ax.grid(axis="y", visible=False)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")

    for bar, row, value in zip(bars, rows, values):
        is_tiny = row["key"] == TINY_KEY
        ax.text(
            value * 1.11,
            bar.get_y() + bar.get_height() / 2,
            fmt(value),
            va="center",
            ha="left",
            fontsize=10,
            color="#102A43" if is_tiny else "#24313D",
            fontweight="bold" if is_tiny else "normal",
        )

    ax.text(
        0.975,
        0.965,
        badge,
        transform=ax.transAxes,
        ha="right",
        va="top",
        fontsize=9.2,
        color="#0B7D6D",
        fontweight="bold",
        bbox=dict(
            boxstyle="round,pad=0.36",
            facecolor="#E6F7F3",
            edgecolor="#0E9F8A",
            linewidth=0.9,
        ),
    )


def draw_advantage_panel(ax, competitors):
    rows = sorted(
        competitors, key=lambda r: r["memory_advantage_x"], reverse=True
    )
    labels = [r["implementation"] for r in rows]
    cpu_vals = [r["cpu_advantage_x"] for r in rows]
    mem_vals = [r["memory_advantage_x"] for r in rows]
    y = list(range(len(rows)))
    h = 0.34

    cpu_bars = ax.barh(
        [v - h / 2 for v in y],
        cpu_vals,
        height=h,
        color="#2563EB",
        edgecolor="white",
        linewidth=0.6,
        label="CPU advantage (x times less CPU than competitor)",
        zorder=3,
    )
    mem_bars = ax.barh(
        [v + h / 2 for v in y],
        mem_vals,
        height=h,
        color="#D97706",
        edgecolor="white",
        linewidth=0.6,
        label="Memory advantage (x times less total memory than competitor)",
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=10.5)
    ax.invert_yaxis()
    ax.set_ylim(len(rows) - 0.42, -1.05)
    ax.set_xscale("log")
    ax.set_xlim(0.9, 320)
    ax.set_xticks([1, 2, 5, 10, 20, 50, 100, 200])
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}x"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.set_xlabel(
        "TinyJIT advantage factor vs each language "
        "(competitor / TinyJIT; log scale; higher is better)",
        fontsize=10.5,
        labelpad=8,
    )
    ax.set_title(
        "One-by-one advantage: TinyJIT uses less CPU and less total process memory than every compared language",
        fontsize=13.5,
        fontweight="bold",
        pad=12,
        loc="left",
    )
    ax.axvline(1.0, color="#0B7D6D", linestyle="--", linewidth=1.3, zorder=5)
    ax.text(
        1.04,
        -0.80,
        "parity (TinyJIT = 1x)",
        color="#0B7D6D",
        fontsize=9,
        fontweight="bold",
        ha="left",
        va="center",
    )
    ax.grid(axis="x", color="#DDE3EA", linewidth=0.8, zorder=0)
    ax.grid(axis="y", visible=False)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")

    for bar, value in zip(cpu_bars, cpu_vals):
        ax.text(
            value * 1.09,
            bar.get_y() + bar.get_height() / 2,
            f"{value:.2f}x",
            va="center",
            ha="left",
            fontsize=9.2,
            color="#1D4ED8",
            fontweight="bold",
        )
    for bar, value in zip(mem_bars, mem_vals):
        ax.text(
            value * 1.09,
            bar.get_y() + bar.get_height() / 2,
            f"{value:.2f}x",
            va="center",
            ha="left",
            fontsize=9.2,
            color="#B45309",
            fontweight="bold",
        )

    ax.legend(
        loc="lower right",
        frameon=True,
        facecolor="#FFFFFF",
        edgecolor="#CBD5E1",
        fontsize=9.5,
    )
    ax.text(
        0.995,
        0.965,
        "9 / 9 LANGUAGES: TINYJIT WINS BOTH",
        transform=ax.transAxes,
        ha="right",
        va="top",
        fontsize=9.2,
        color="#0B7D6D",
        fontweight="bold",
        bbox=dict(
            boxstyle="round,pad=0.36",
            facecolor="#E6F7F3",
            edgecolor="#0E9F8A",
            linewidth=0.9,
        ),
    )


def draw_chart(png_path, svg_path, tiny, competitors):
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "axes.edgecolor": "#B8C2CC",
            "axes.labelcolor": "#24313D",
            "text.color": "#24313D",
            "xtick.color": "#4A5865",
            "ytick.color": "#24313D",
        }
    )

    cpu_rows = sorted([tiny] + competitors, key=lambda r: r["total_cpu_s"])
    mem_rows = sorted([tiny] + competitors, key=lambda r: r["total_mem_mib"])

    fig = plt.figure(figsize=(18.2, 12.9), dpi=215)
    fig.patch.set_facecolor("#F8FAFC")
    gs = fig.add_gridspec(
        2,
        2,
        height_ratios=[1.0, 0.95],
        hspace=0.36,
        wspace=0.42,
        left=0.135,
        right=0.975,
        top=0.875,
        bottom=0.145,
    )
    ax_cpu = fig.add_subplot(gs[0, 0])
    ax_mem = fig.add_subplot(gs[0, 1])
    ax_adv = fig.add_subplot(gs[1, :])
    for ax in (ax_cpu, ax_mem, ax_adv):
        ax.set_facecolor("#FFFFFF")

    def cpu_fmt(v):
        return f"{v:.3f} s" if v < 10 else f"{v:.1f} s"

    def mem_fmt(v):
        return f"{v:,.2f} MiB"

    draw_metric_panel(
        ax_cpu,
        cpu_rows,
        "total_cpu_s",
        "Total CPU time (s, log scale, lower is better)",
        "Total CPU time — whole flow",
        "TINYJIT #1 — LOWEST TOTAL CPU",
        cpu_fmt,
        [1, 2, 5, 10, 20, 50, 100, 200],
    )
    draw_metric_panel(
        ax_mem,
        mem_rows,
        "total_mem_mib",
        "Total process memory, sum of peak RSS (MiB, log scale, lower is better)",
        "Total memory — whole flow",
        "TINYJIT #1 — LOWEST TOTAL MEMORY",
        mem_fmt,
        [100, 300, 1000, 3000, 10000],
    )
    draw_advantage_panel(ax_adv, competitors)

    fig.suptitle(
        "TinyJIT Advantage Benchmark — KMP-5000 Whole-Flow",
        fontsize=23,
        fontweight="bold",
        x=0.045,
        y=0.978,
        ha="left",
        color="#102A43",
    )
    fig.text(
        0.045,
        0.925,
        "5000-function KMP package · 30 concurrent clients · 5000 calls to kmp_000 · "
        "full package build/load + compile + run flow · lower is better",
        fontsize=12,
        color="#4A5865",
        ha="left",
    )
    fig.text(
        0.045,
        0.026,
        "Metric: CPU = user+sys CPU total of the entire flow (including compiler / cache daemon processes). "
        "Memory = sum of peak RSS of all processes (MiB; shared pages are counted per process, upper bound).\n"
        "Honest context: TinyJIT is #1 of 10 on total CPU and total memory; #2 on peak concurrent memory "
        "(LuaJIT 46.88 MiB vs TinyJIT 98.06 MiB) and #2 on wall time (LuaJIT 0.236 s vs TinyJIT 0.340 s).\n"
        "Source: bench/results/kmp5000_flow_same_function_all.csv (Apple M1 Pro, macOS 26.5 arm64, 2026-12-26). "
        "Generated by bench/tinyjit_advantage.py.",
        fontsize=8.9,
        color="#65758B",
        ha="left",
        linespacing=1.55,
    )

    fig.savefig(png_path, bbox_inches="tight", facecolor=fig.get_facecolor())
    fig.savefig(svg_path, bbox_inches="tight", facecolor=fig.get_facecolor())
    plt.close(fig)


def load_breakdown(breakdown_path, tiny):
    with open(breakdown_path, "r", encoding="utf-8") as f:
        raw = json.load(f)
    summary = raw.get("summary", {})
    rows = []
    for key in CV_ORDER:
        if key not in summary:
            raise SystemExit(
                f"missing language {key!r} in breakdown JSON {breakdown_path}"
            )
        data = summary[key]
        b = data.get("compile_run_breakdown")
        ro = data.get("run_only")
        if not b or not ro:
            raise SystemExit(
                f"breakdown JSON {breakdown_path} lacks run-only or "
                f"compile_run_breakdown for {key!r}; rerun bench/kmp5000_flow.py"
            )
        row = {
            "key": key,
            "implementation": LABELS[key],
            "package_build_cpu_s": b["package_build_cpu_s"],
            "package_build_rss_mib": b["package_build_rss_mib"],
            "task_compile_cpu_s": b["task_compile_cpu_s"],
            "task_compile_cpu_avg_s": b["task_compile_cpu_avg_s"],
            "task_compile_rss_sum_mib": b["task_compile_rss_sum_mib"],
            "task_compile_rss_avg_mib": b["task_compile_rss_avg_mib"],
            "task_compile_rss_max_mib": b["task_compile_rss_max_mib"],
            "compile_cpu_total_s": b["compile_cpu_total_s"],
            "compile_rss_sum_mib": b["compile_rss_sum_mib"],
            "compile_process_rss_max_mib": b["compile_process_rss_max_mib"],
            "pipeline_run_cpu_s": b["run_cpu_s"],
            "pipeline_run_cpu_avg_s": b["run_cpu_avg_s"],
            "pipeline_run_rss_sum_mib": b["run_rss_sum_mib"],
            "pipeline_run_rss_avg_mib": b["run_rss_avg_mib"],
            "pipeline_run_process_rss_max_mib": b["run_process_rss_max_mib"],
            "run_only_cpu_s": ro["cpu_s"],
            "run_only_cpu_avg_s": ro["cpu_avg_per_task_s"],
            "run_only_wall_s": ro["wall_s"],
            "run_only_rss_sum_mib": mib(ro["total_mem_sum_bytes"]),
            "run_only_rss_avg_mib": mib(ro["avg_mem_per_task_bytes"]),
            "run_only_max_process_rss_mib": mib(ro["max_process_rss_bytes"]),
            "compile_plus_run_cpu_s": data["total_cpu_s"],
            "compile_plus_run_wall_s": data["flow_wall_s"],
            "compile_plus_run_rss_sum_mib": mib(data["total_mem_sum_bytes"]),
            "compile_plus_run_peak_conc_mem_mib": mib(
                data["peak_conc_mem_bytes"]
            ),
            "compile_plus_run_avg_conc_mem_mib": mib(
                data["avg_conc_mem_bytes"]
            ),
            "compile_plus_run_max_process_rss_mib": mib(
                data["max_process_rss_bytes"]
            ),
        }
        row["compile_run_cpu_multiple"] = (
            row["compile_plus_run_cpu_s"] / row["run_only_cpu_s"]
        )
        row["compile_run_memory_multiple"] = (
            row["compile_plus_run_rss_sum_mib"]
            / row["run_only_rss_sum_mib"]
        )
        row["tinyjit_cpu_advantage_vs_compile_run"] = (
            row["compile_plus_run_cpu_s"] / tiny["total_cpu_s"]
        )
        row["tinyjit_memory_advantage_vs_compile_run"] = (
            row["compile_plus_run_rss_sum_mib"] / tiny["total_mem_mib"]
        )
        row["native_run_only_cpu_vs_tinyjit_full_flow"] = (
            tiny["total_cpu_s"] / row["run_only_cpu_s"]
        )
        row["native_run_only_mem_vs_tinyjit_full_flow"] = (
            tiny["total_mem_mib"] / row["run_only_rss_sum_mib"]
        )
        rows.append(row)
    rows.sort(key=lambda r: r["compile_plus_run_cpu_s"])
    return raw.get("config", {}), rows


CV_CSV_COLUMNS = [
    "implementation",
    "key",
    "run_only_cpu_s",
    "compile_plus_run_cpu_s",
    "compile_run_cpu_multiple",
    "run_only_rss_sum_mib",
    "compile_plus_run_rss_sum_mib",
    "compile_run_memory_multiple",
    "compile_plus_run_peak_conc_mem_mib",
    "run_only_max_process_rss_mib",
    "package_build_cpu_s",
    "task_compile_cpu_s",
    "compile_cpu_total_s",
    "compile_rss_sum_mib",
    "tinyjit_cpu_advantage_vs_compile_run",
    "tinyjit_memory_advantage_vs_compile_run",
    "native_run_only_cpu_vs_tinyjit_full_flow",
    "native_run_only_mem_vs_tinyjit_full_flow",
    "compile_plus_run_wall_s",
    "run_only_wall_s",
]


def write_breakdown_reports(out_dir, config, tiny, rows):
    base = os.path.join(out_dir, "tinyjit_advantage_compile_vs_run")
    def rng(key):
        return [min(r[key] for r in rows), max(r[key] for r in rows)]

    payload = {
        "benchmark": {
            "name": (
                "TinyJIT Advantage — C/Zig/Rust/Go run-only vs compile+run"
            ),
            "description": (
                "KMP-5000 whole-flow same-function: run-only = 30 already-built "
                "task binaries executed concurrently with no compiler active; "
                "compile+run = full flow (package build + 30 task compile/link + "
                "run). Metrics: CPU user+sys; memory = sum of per-process peak "
                "RSS (MiB, shared pages counted per process, upper bound)."
            ),
            "config": config,
        },
        "tinyjit_reference": {
            "implementation": TINY_LABEL,
            "total_cpu_s": tiny["total_cpu_s"],
            "total_mem_mib": tiny["total_mem_mib"],
            "peak_conc_mem_mib": tiny["peak_conc_mem_mib"],
            "flow_wall_s": tiny["flow_wall_s"],
        },
        "rows": rows,
        "summary": {
            "native_run_only_cpu_range_s": rng("run_only_cpu_s"),
            "native_run_only_mem_range_mib": rng("run_only_rss_sum_mib"),
            "compile_plus_run_cpu_range_s": rng("compile_plus_run_cpu_s"),
            "compile_plus_run_mem_range_mib": rng(
                "compile_plus_run_rss_sum_mib"
            ),
            "compile_run_cpu_multiple_range": rng(
                "compile_run_cpu_multiple"
            ),
            "compile_run_memory_multiple_range": rng(
                "compile_run_memory_multiple"
            ),
            "tinyjit_cpu_advantage_vs_compile_run_range": rng(
                "tinyjit_cpu_advantage_vs_compile_run"
            ),
            "tinyjit_memory_advantage_vs_compile_run_range": rng(
                "tinyjit_memory_advantage_vs_compile_run"
            ),
            "native_run_only_cpu_vs_tinyjit_full_flow_range": rng(
                "native_run_only_cpu_vs_tinyjit_full_flow"
            ),
            "native_run_only_mem_vs_tinyjit_full_flow_range": rng(
                "native_run_only_mem_vs_tinyjit_full_flow"
            ),
        },
    }
    with open(base + ".json", "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)
        f.write("\n")

    with open(base + ".csv", "w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=CV_CSV_COLUMNS)
        writer.writeheader()
        for row in rows:
            writer.writerow(
                {
                    "implementation": row["implementation"],
                    "key": row["key"],
                    "run_only_cpu_s": f"{row['run_only_cpu_s']:.6f}",
                    "compile_plus_run_cpu_s": (
                        f"{row['compile_plus_run_cpu_s']:.6f}"
                    ),
                    "compile_run_cpu_multiple": (
                        f"{row['compile_run_cpu_multiple']:.3f}"
                    ),
                    "run_only_rss_sum_mib": (
                        f"{row['run_only_rss_sum_mib']:.4f}"
                    ),
                    "compile_plus_run_rss_sum_mib": (
                        f"{row['compile_plus_run_rss_sum_mib']:.4f}"
                    ),
                    "compile_run_memory_multiple": (
                        f"{row['compile_run_memory_multiple']:.3f}"
                    ),
                    "compile_plus_run_peak_conc_mem_mib": (
                        f"{row['compile_plus_run_peak_conc_mem_mib']:.4f}"
                    ),
                    "run_only_max_process_rss_mib": (
                        f"{row['run_only_max_process_rss_mib']:.4f}"
                    ),
                    "package_build_cpu_s": (
                        f"{row['package_build_cpu_s']:.6f}"
                    ),
                    "task_compile_cpu_s": (
                        f"{row['task_compile_cpu_s']:.6f}"
                    ),
                    "compile_cpu_total_s": (
                        f"{row['compile_cpu_total_s']:.6f}"
                    ),
                    "compile_rss_sum_mib": (
                        f"{row['compile_rss_sum_mib']:.4f}"
                    ),
                    "tinyjit_cpu_advantage_vs_compile_run": (
                        f"{row['tinyjit_cpu_advantage_vs_compile_run']:.3f}"
                    ),
                    "tinyjit_memory_advantage_vs_compile_run": (
                        f"{row['tinyjit_memory_advantage_vs_compile_run']:.3f}"
                    ),
                    "native_run_only_cpu_vs_tinyjit_full_flow": (
                        f"{row['native_run_only_cpu_vs_tinyjit_full_flow']:.3f}"
                    ),
                    "native_run_only_mem_vs_tinyjit_full_flow": (
                        f"{row['native_run_only_mem_vs_tinyjit_full_flow']:.3f}"
                    ),
                    "compile_plus_run_wall_s": (
                        f"{row['compile_plus_run_wall_s']:.6f}"
                    ),
                    "run_only_wall_s": f"{row['run_only_wall_s']:.6f}",
                }
            )

    lines = [
        "# TinyJIT Advantage — C / Zig / Rust / Go: run-only vs compile + run",
        "",
        "KMP-5000 whole-flow same-function benchmark: 5000-function package,",
        "30 concurrent tasks, 166/167 calls per task, repeats 1, text length 4096.",
        "",
        "- **Run only**: 30 already-built task binaries executed concurrently with",
        "  no compiler processes active (fresh pure run-only phase in",
        "  `bench/kmp5000_flow.py`).",
        "- **Compile + run**: full flow = one 5000-function package build +",
        "  30 task compile/link + run.",
        "- **Memory**: total process memory = sum of per-process peak RSS (MiB;",
        "  shared pages counted per process, upper bound).",
        f"- **TinyJIT reference** (full flow): {tiny['total_cpu_s']:.3f} s CPU,",
        f"  {tiny['total_mem_mib']:.2f} MiB total memory,",
        f"  {tiny['peak_conc_mem_mib']:.2f} MiB peak concurrent memory.",
        "",
        "## One-by-one: run-only vs compile + run",
        "",
        "| Language | Run-only CPU (s) | Compile+run CPU (s) | Compile+run / run-only CPU | Run-only total memory (MiB) | Compile+run total memory (MiB) | Compile+run / run-only memory | TinyJIT CPU advantage vs compile+run | TinyJIT memory advantage vs compile+run |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in rows:
        lines.append(
            f"| {row['implementation']} | {row['run_only_cpu_s']:.3f} | "
            f"{row['compile_plus_run_cpu_s']:.3f} | "
            f"**{row['compile_run_cpu_multiple']:.1f}x** | "
            f"{row['run_only_rss_sum_mib']:.2f} | "
            f"{row['compile_plus_run_rss_sum_mib']:,.2f} | "
            f"**{row['compile_run_memory_multiple']:.1f}x** | "
            f"**{row['tinyjit_cpu_advantage_vs_compile_run']:.2f}x** | "
            f"**{row['tinyjit_memory_advantage_vs_compile_run']:.2f}x** |"
        )
    lines += [
        "",
        "## Detailed compile / run breakdown",
        "",
        "| Language | Package build CPU (s) | 30 task compile CPU (s) | Compile CPU total (s) | Compile RSS sum (MiB) | Run-only CPU (s) | Run-only total mem (MiB) | Compile+run total mem (MiB) | Compile+run peak conc. mem (MiB) | Run-only max process RSS (MiB) |",
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in rows:
        lines.append(
            f"| {row['implementation']} | {row['package_build_cpu_s']:.3f} | "
            f"{row['task_compile_cpu_s']:.3f} | "
            f"{row['compile_cpu_total_s']:.3f} | "
            f"{row['compile_rss_sum_mib']:,.2f} | "
            f"{row['run_only_cpu_s']:.3f} | "
            f"{row['run_only_rss_sum_mib']:.2f} | "
            f"{row['compile_plus_run_rss_sum_mib']:,.2f} | "
            f"{row['compile_plus_run_peak_conc_mem_mib']:,.2f} | "
            f"{row['run_only_max_process_rss_mib']:.2f} |"
        )
    cpu_adv = [r["tinyjit_cpu_advantage_vs_compile_run"] for r in rows]
    mem_adv = [r["tinyjit_memory_advantage_vs_compile_run"] for r in rows]
    ro_cpu_ratio = [
        r["native_run_only_cpu_vs_tinyjit_full_flow"] for r in rows
    ]
    ro_mem_ratio = [
        r["native_run_only_mem_vs_tinyjit_full_flow"] for r in rows
    ]
    lines += [
        "",
        "## Reading",
        "",
        "- If binaries are already built (run-only), native C/Zig/Rust/Go are",
        f"  faster and smaller than TinyJIT's full flow: run-only CPU is",
        f"  **{min(ro_cpu_ratio):.2f}x–{max(ro_cpu_ratio):.2f}x lower** and",
        f"  run-only total memory is **{min(ro_mem_ratio):.2f}x–{max(ro_mem_ratio):.2f}x lower**",
        f"  than TinyJIT full-flow reference ({tiny['total_cpu_s']:.3f} s /",
        f"  {tiny['total_mem_mib']:.2f} MiB).",
        "- Once the complete compile + run flow is included, TinyJIT is better",
        f"  than all four: **{min(cpu_adv):.2f}x–{max(cpu_adv):.2f}x less CPU** and",
        f"  **{min(mem_adv):.2f}x–{max(mem_adv):.2f}x less total process memory**",
        "  than compile+run C/Zig/Rust/Go.",
        "- Compile + run is dramatically more expensive than run-only for the",
        f"  native languages: **{min(r['compile_run_cpu_multiple'] for r in rows):.1f}x–{max(r['compile_run_cpu_multiple'] for r in rows):.1f}x CPU** and",
        f"  **{min(r['compile_run_memory_multiple'] for r in rows):.1f}x–{max(r['compile_run_memory_multiple'] for r in rows):.1f}x total memory**.",
        "- This is a whole-flow shared-package benchmark; it is not a claim that",
        "  TinyJIT beats native AOT binaries on pure runtime CPU/memory.",
        "",
        "Sources: `bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json`,",
        "`bench/results/kmp5000_flow_same_function_tinyjit.json`; generated by",
        "`bench/tinyjit_advantage.py`.",
        "",
    ]
    with open(base + ".md", "w", encoding="utf-8") as f:
        f.write("\n".join(lines))

    # Keep the canonical breakdown CSV / Markdown in sync with the raw JSON.
    raw_csv = os.path.join(
        out_dir, "kmp5000_flow_c_zig_go_rust_compile_vs_run.csv"
    )
    raw_columns = [
        "language",
        "package_build_cpu_s",
        "task_compile_cpu_s",
        "task_compile_cpu_avg_s",
        "compile_cpu_total_s",
        "run_cpu_s",
        "run_cpu_avg_s",
        "package_build_rss_mib",
        "task_compile_rss_sum_mib",
        "task_compile_rss_avg_mib",
        "task_compile_rss_max_mib",
        "compile_rss_sum_mib",
        "compile_process_rss_max_mib",
        "run_rss_sum_mib",
        "run_rss_avg_mib",
        "run_process_rss_max_mib",
        "run_only_cpu_s",
        "run_only_cpu_avg_s",
        "run_only_rss_sum_mib",
        "run_only_rss_avg_mib",
        "run_only_max_process_rss_mib",
        "compile_plus_run_cpu_s",
        "compile_plus_run_rss_sum_mib",
        "compile_plus_run_peak_conc_mem_mib",
    ]
    with open(raw_csv, "w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=raw_columns)
        writer.writeheader()
        for row in rows:
            writer.writerow(
                {
                    "language": row["implementation"],
                    "package_build_cpu_s": f"{row['package_build_cpu_s']:.6f}",
                    "task_compile_cpu_s": f"{row['task_compile_cpu_s']:.6f}",
                    "task_compile_cpu_avg_s": (
                        f"{row['task_compile_cpu_avg_s']:.6f}"
                    ),
                    "compile_cpu_total_s": (
                        f"{row['compile_cpu_total_s']:.6f}"
                    ),
                    "run_cpu_s": f"{row['pipeline_run_cpu_s']:.6f}",
                    "run_cpu_avg_s": f"{row['pipeline_run_cpu_avg_s']:.6f}",
                    "package_build_rss_mib": (
                        f"{row['package_build_rss_mib']:.6f}"
                    ),
                    "task_compile_rss_sum_mib": (
                        f"{row['task_compile_rss_sum_mib']:.6f}"
                    ),
                    "task_compile_rss_avg_mib": (
                        f"{row['task_compile_rss_avg_mib']:.6f}"
                    ),
                    "task_compile_rss_max_mib": (
                        f"{row['task_compile_rss_max_mib']:.6f}"
                    ),
                    "compile_rss_sum_mib": (
                        f"{row['compile_rss_sum_mib']:.6f}"
                    ),
                    "compile_process_rss_max_mib": (
                        f"{row['compile_process_rss_max_mib']:.6f}"
                    ),
                    "run_rss_sum_mib": (
                        f"{row['pipeline_run_rss_sum_mib']:.6f}"
                    ),
                    "run_rss_avg_mib": (
                        f"{row['pipeline_run_rss_avg_mib']:.6f}"
                    ),
                    "run_process_rss_max_mib": (
                        f"{row['pipeline_run_process_rss_max_mib']:.6f}"
                    ),
                    "run_only_cpu_s": f"{row['run_only_cpu_s']:.6f}",
                    "run_only_cpu_avg_s": (
                        f"{row['run_only_cpu_avg_s']:.6f}"
                    ),
                    "run_only_rss_sum_mib": (
                        f"{row['run_only_rss_sum_mib']:.6f}"
                    ),
                    "run_only_rss_avg_mib": (
                        f"{row['run_only_rss_avg_mib']:.6f}"
                    ),
                    "run_only_max_process_rss_mib": (
                        f"{row['run_only_max_process_rss_mib']:.6f}"
                    ),
                    "compile_plus_run_cpu_s": (
                        f"{row['compile_plus_run_cpu_s']:.6f}"
                    ),
                    "compile_plus_run_rss_sum_mib": (
                        f"{row['compile_plus_run_rss_sum_mib']:.6f}"
                    ),
                    "compile_plus_run_peak_conc_mem_mib": (
                        f"{row['compile_plus_run_peak_conc_mem_mib']:.6f}"
                    ),
                }
            )

    raw_md = os.path.join(
        out_dir, "kmp5000_flow_c_zig_go_rust_compile_vs_run.md"
    )
    rlines = [
        "# C / Zig / Go / Rust compile-vs-run breakdown",
        "",
        "KMP-5000 whole-flow same-function benchmark: 5000-function package,",
        "30 concurrent tasks, 166/167 calls per task, repeats 1, text length 4096.",
        "",
        "`run_only` = 30 already-built task binaries executed concurrently with no",
        "compiler processes active (pure run-only phase). `compile + run` = full",
        "flow including package build and 30 task compile/link.",
        "",
        "## CPU (seconds)",
        "",
        "| Language | package build | 30 task compile | compile total | run only | compile + run |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in rows:
        rlines.append(
            f"| {row['implementation']} | {row['package_build_cpu_s']:.3f} | "
            f"{row['task_compile_cpu_s']:.3f} | "
            f"{row['compile_cpu_total_s']:.3f} | "
            f"**{row['run_only_cpu_s']:.3f}** | "
            f"**{row['compile_plus_run_cpu_s']:.3f}** |"
        )
    rlines += [
        "",
        "## Memory (MiB)",
        "",
        "| Language | compile RSS sum | run-only total mem | compile+run total mem | compile+run peak conc. | run-only max process RSS |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for row in rows:
        rlines.append(
            f"| {row['implementation']} | "
            f"{row['compile_rss_sum_mib']:,.2f} | "
            f"**{row['run_only_rss_sum_mib']:.2f}** | "
            f"**{row['compile_plus_run_rss_sum_mib']:,.2f}** | "
            f"{row['compile_plus_run_peak_conc_mem_mib']:,.2f} | "
            f"{row['run_only_max_process_rss_mib']:.2f} |"
        )
    rlines += [
        "",
        "## Compile + run vs run-only multiples",
        "",
        "| Language | compile+run / run-only CPU | compile+run / run-only memory |",
        "| --- | ---: | ---: |",
    ]
    for row in rows:
        rlines.append(
            f"| {row['implementation']} | "
            f"**{row['compile_run_cpu_multiple']:.1f}x** | "
            f"**{row['compile_run_memory_multiple']:.1f}x** |"
        )
    rlines += [
        "",
        "## Observations",
        "",
        "- Run-only CPU is tiny for all four languages: "
        f"{min(r['run_only_cpu_s'] for r in rows):.3f}–"
        f"{max(r['run_only_cpu_s'] for r in rows):.3f} s total for 30 concurrent processes.",
        "- Run-only total memory is "
        f"{min(r['run_only_rss_sum_mib'] for r in rows):.2f}–"
        f"{max(r['run_only_rss_sum_mib'] for r in rows):.2f} MiB; compile+run "
        "total memory is dominated by compiler RSS.",
        "- Compile + run costs "
        f"{min(r['compile_run_cpu_multiple'] for r in rows):.0f}x–"
        f"{max(r['compile_run_cpu_multiple'] for r in rows):.0f}x the run-only CPU and "
        f"{min(r['compile_run_memory_multiple'] for r in rows):.0f}x–"
        f"{max(r['compile_run_memory_multiple'] for r in rows):.0f}x the run-only total memory.",
        "- TinyJIT full-flow reference: "
        f"{tiny['total_cpu_s']:.3f} s CPU, {tiny['total_mem_mib']:.2f} MiB total memory, "
        f"{tiny['peak_conc_mem_mib']:.2f} MiB peak concurrent memory.",
        "",
    ]
    with open(raw_md, "w", encoding="utf-8") as f:
        f.write("\n".join(rlines))


def draw_compile_vs_run_chart(png_path, svg_path, tiny, rows):
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "axes.edgecolor": "#B8C2CC",
            "axes.labelcolor": "#24313D",
            "text.color": "#24313D",
            "xtick.color": "#4A5865",
            "ytick.color": "#24313D",
        }
    )
    fig = plt.figure(figsize=(16.2, 9.2), dpi=220)
    fig.patch.set_facecolor("#F8FAFC")
    gs = fig.add_gridspec(
        1,
        2,
        wspace=0.38,
        left=0.13,
        right=0.975,
        top=0.79,
        bottom=0.185,
    )
    ax_cpu = fig.add_subplot(gs[0, 0])
    ax_mem = fig.add_subplot(gs[0, 1])
    for ax in (ax_cpu, ax_mem):
        ax.set_facecolor("#FFFFFF")

    def draw_panel(
        ax,
        run_key,
        full_key,
        xlabel,
        fmt,
        ticks,
        tiny_val,
        tiny_fmt,
    ):
        labels = [r["implementation"] for r in rows]
        y = list(range(len(rows)))
        h = 0.31
        run_vals = [r[run_key] for r in rows]
        full_vals = [r[full_key] for r in rows]
        bars_run = ax.barh(
            [v - h / 2 for v in y],
            run_vals,
            height=h,
            color="#2563EB",
            edgecolor="white",
            linewidth=0.6,
            label="Run only (30 tasks concurrently)",
            zorder=3,
        )
        bars_full = ax.barh(
            [v + h / 2 for v in y],
            full_vals,
            height=h,
            color="#5C7898",
            edgecolor="white",
            linewidth=0.6,
            label="Compile + run (full flow)",
            zorder=3,
        )
        ax.set_yticks(y)
        ax.set_yticklabels(labels, fontsize=11)
        ax.invert_yaxis()
        ax.set_ylim(len(rows) - 0.4, -1.02)
        ax.set_xscale("log")
        ax.set_xlim(min(run_vals) * 0.55, max(full_vals) * 3.3)
        ax.set_xticks(ticks)
        ax.xaxis.set_major_formatter(
            mticker.FuncFormatter(lambda v, _: f"{v:g}")
        )
        ax.xaxis.set_minor_locator(mticker.NullLocator())
        ax.set_xlabel(xlabel, fontsize=10.8, labelpad=8)
        ax.grid(axis="x", color="#DDE3EA", linewidth=0.8, zorder=0)
        ax.grid(axis="y", visible=False)
        for spine in ("top", "right"):
            ax.spines[spine].set_visible(False)
        ax.spines["left"].set_color("#B8C2CC")
        ax.spines["bottom"].set_color("#B8C2CC")

        ax.axvline(
            tiny_val,
            color="#0B7D6D",
            linestyle="--",
            linewidth=1.4,
            zorder=5,
        )
        ax.text(
            tiny_val * 1.07,
            -0.72,
            f"TinyJIT full flow: {tiny_fmt(tiny_val)}",
            color="#0B7D6D",
            fontsize=9.4,
            fontweight="bold",
            ha="left",
            va="center",
        )

        for bar, value in zip(bars_run, run_vals):
            ax.text(
                value * 1.09,
                bar.get_y() + bar.get_height() / 2,
                fmt(value),
                va="center",
                ha="left",
                fontsize=9.8,
                color="#1D4ED8",
                fontweight="bold",
            )
        for bar, value in zip(bars_full, full_vals):
            ax.text(
                value * 1.09,
                bar.get_y() + bar.get_height() / 2,
                fmt(value),
                va="center",
                ha="left",
                fontsize=9.8,
                color="#334E6F",
                fontweight="bold",
            )

    def cpu_fmt(v):
        if v < 1:
            return f"{v:.3f} s"
        if v < 10:
            return f"{v:.2f} s"
        return f"{v:.1f} s"

    def mem_fmt(v):
        return f"{v:,.2f} MiB"

    draw_panel(
        ax_cpu,
        "run_only_cpu_s",
        "compile_plus_run_cpu_s",
        "CPU time (s, log scale, lower is better)",
        cpu_fmt,
        [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200],
        tiny["total_cpu_s"],
        cpu_fmt,
    )
    draw_panel(
        ax_mem,
        "run_only_rss_sum_mib",
        "compile_plus_run_rss_sum_mib",
        "Total process memory, sum of peak RSS (MiB, log scale, lower is better)",
        mem_fmt,
        [30, 50, 100, 200, 500, 1000, 2000, 5000, 10000],
        tiny["total_mem_mib"],
        mem_fmt,
    )

    ax_cpu.set_title(
        "CPU time — run-only vs compile + run",
        fontsize=14.5,
        fontweight="bold",
        pad=12,
        loc="left",
    )
    ax_mem.set_title(
        "Total memory — run-only vs compile + run",
        fontsize=14.5,
        fontweight="bold",
        pad=12,
        loc="left",
    )

    handles, labels = ax_cpu.get_legend_handles_labels()
    from matplotlib.lines import Line2D

    handles.append(
        Line2D(
            [0],
            [0],
            color="#0B7D6D",
            linestyle="--",
            linewidth=1.4,
            label="TinyJIT full flow (reference)",
        )
    )
    fig.legend(
        handles,
        labels + ["TinyJIT full flow (reference)"],
        loc="upper right",
        bbox_to_anchor=(0.975, 0.905),
        ncol=3,
        frameon=True,
        facecolor="#FFFFFF",
        edgecolor="#CBD5E1",
        fontsize=9.6,
    )

    fig.suptitle(
        "C / Zig / Rust / Go — Run-only vs Compile + Run (CPU & Memory)",
        fontsize=22,
        fontweight="bold",
        x=0.045,
        y=0.975,
        ha="left",
        color="#102A43",
    )
    fig.text(
        0.045,
        0.92,
        "KMP-5000 whole-flow same-function · 30 concurrent tasks · full 5000-function package · "
        "Apple M1 Pro (macOS 26.5 arm64), 2026-12-26",
        fontsize=11.5,
        color="#4A5865",
        ha="left",
    )
    cpu_adv = [r["tinyjit_cpu_advantage_vs_compile_run"] for r in rows]
    mem_adv = [r["tinyjit_memory_advantage_vs_compile_run"] for r in rows]
    ro_cpu_ratio = [
        r["native_run_only_cpu_vs_tinyjit_full_flow"] for r in rows
    ]
    ro_mem_ratio = [
        r["native_run_only_mem_vs_tinyjit_full_flow"] for r in rows
    ]
    fig.text(
        0.045,
        0.028,
        "Run only = 30 already-built task binaries executed concurrently, no compiler active. "
        "Compile + run = full flow: 5000-function package build + 30 task compile/link + run.\n"
        "Memory = total process memory (sum of per-process peak RSS, MiB; shared pages counted per process, upper bound). "
        "Native run-only beats TinyJIT's full flow (CPU "
        f"{min(ro_cpu_ratio):.1f}–{max(ro_cpu_ratio):.1f}x lower, memory "
        f"{min(ro_mem_ratio):.2f}–{max(ro_mem_ratio):.2f}x lower), but compile+run costs "
        f"{min(cpu_adv):.1f}–{max(cpu_adv):.1f}x more CPU and "
        f"{min(mem_adv):.1f}–{max(mem_adv):.1f}x more total memory than TinyJIT.\n"
        "Source: bench/results/kmp5000_flow_c_zig_go_rust_compile_vs_run.json "
        "(fresh run with pure run-only phase) + kmp5000_flow_same_function_tinyjit.json. "
        "Generated by bench/tinyjit_advantage.py.",
        fontsize=8.7,
        color="#65758B",
        ha="left",
        linespacing=1.55,
    )

    fig.savefig(png_path, bbox_inches="tight", facecolor=fig.get_facecolor())
    fig.savefig(svg_path, bbox_inches="tight", facecolor=fig.get_facecolor())
    plt.close(fig)


def main():
    args = parse_args()
    config, tiny, competitors = load_data(
        args.baseline_json, args.tinyjit_json
    )
    all_rows, rankings = enrich_and_rank(tiny, competitors)
    breakdown_config, breakdown_rows = load_breakdown(
        args.breakdown_json, tiny
    )

    os.makedirs(args.out_dir, exist_ok=True)
    base = os.path.join(args.out_dir, "tinyjit_advantage_kmp5000_flow")
    payload = write_json(base + ".json", config, tiny, competitors, rankings)
    write_csv(base + ".csv", all_rows)
    write_markdown_table(base + ".md", tiny, competitors)
    draw_chart(args.png, args.svg, tiny, competitors)
    write_breakdown_reports(
        args.out_dir, breakdown_config, tiny, breakdown_rows
    )
    draw_compile_vs_run_chart(
        args.compile_vs_run_png, args.compile_vs_run_svg, tiny, breakdown_rows
    )

    print(f"wrote {base}.json")
    print(f"wrote {base}.csv")
    print(f"wrote {base}.md")
    print(f"wrote {args.png}")
    print(f"wrote {args.svg}")
    cv_base = os.path.join(args.out_dir, "tinyjit_advantage_compile_vs_run")
    print(f"wrote {cv_base}.json")
    print(f"wrote {cv_base}.csv")
    print(f"wrote {cv_base}.md")
    print(f"wrote {args.compile_vs_run_png}")
    print(f"wrote {args.compile_vs_run_svg}")
    print(
        "wrote "
        + os.path.join(
            args.out_dir, "kmp5000_flow_c_zig_go_rust_compile_vs_run.csv"
        )
    )
    print(
        "wrote "
        + os.path.join(
            args.out_dir, "kmp5000_flow_c_zig_go_rust_compile_vs_run.md"
        )
    )
    s = payload["summary"]
    print(
        "TinyJIT ranks: total_cpu=#{} total_mem=#{} peak_conc_mem=#{} wall=#{}".format(
            s["tinyjit_rank_total_cpu"],
            s["tinyjit_rank_total_mem"],
            s["tinyjit_rank_peak_conc_mem"],
            s["tinyjit_rank_wall"],
        )
    )


if __name__ == "__main__":
    main()
