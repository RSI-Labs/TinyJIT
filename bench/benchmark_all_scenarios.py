#!/usr/bin/env python3
"""Generate one consolidated TinyJIT all-scenarios benchmark poster.

The poster summarizes all benchmark scenarios measured in this workspace:
  * 10 classic / application scenarios: TinyJIT vs fastest time and lowest
    peak RSS competitor in each scenario card.
  * JIT vs interpreter speedup inside TinyJIT.
  * KMP-5000 whole-flow: all 10 languages on total CPU and total memory.
  * Startup / agent file I/O latency.
  * C/Zig/Rust/Go run-only vs compile+run CPU and total memory.

Outputs:
  bench/BENCHMARK_ALL_SCENARIOS.png
  bench/BENCHMARK_ALL_SCENARIOS.svg
"""

import os
import textwrap

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker
from matplotlib.lines import Line2D
from matplotlib.patches import Patch


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_PNG = os.path.join(ROOT, "bench", "BENCHMARK_ALL_SCENARIOS.png")
OUT_SVG = os.path.join(ROOT, "bench", "BENCHMARK_ALL_SCENARIOS.svg")

BG = "#F3F5F8"
CARD = "#FFFFFF"
BORDER = "#D9E0E8"
TEXT = "#102A43"
MUTED = "#5B6B7C"
GRID = "#E3E8EE"
TEAL = "#0E9F8A"
TEAL_DARK = "#0B7D6D"
TEAL_BG = "#E6F7F3"
SLATE = "#5C7898"
BLUE = "#2563EB"
ORANGE = "#D97706"
PALE_BLUE = "#A7B4C2"


# Classic / application scenarios.  Values are from bench/BENCHMARK_SUMMARY_ALL.md
# and the underlying reports on Apple M1 Pro (macOS 26.5 arm64).
CLASSIC_CARDS = [
    {
        "title": "BinaryTrees",
        "subtitle": "depth 18 · raw_ptr / raw_slice JIT",
        "time": {
            "tiny": 1570.0,
            "other": 570.0,
            "other_label": "Bun 1.1.21",
            "other_short": "Bun 1.1.21",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 10.39,
            "other": 17.45,
            "other_label": "C++ -O3",
            "other_short": "C++ -O3",
            "tiny_best": True,
        },
    },
    {
        "title": "NSieve",
        "subtitle": "input 12 · byte_array sieve",
        "time": {
            "tiny": 2594.7,
            "other": 288.0,
            "other_label": "C (clang -O3)",
            "other_short": "C -O3",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 40.9,
            "other": 7.5,
            "other_label": "C++ vector<bool>",
            "other_short": "C++ bitset",
            "tiny_best": False,
        },
    },
    {
        "title": "Mandelbrot",
        "subtitle": "input 5000 · f64 loop JIT",
        "time": {
            "tiny": 3098.4,
            "other": 1441.7,
            "other_label": "C (clang -O3)",
            "other_short": "C -O3",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 5.4,
            "other": 4.4,
            "other_label": "C (clang -O3)",
            "other_short": "C -O3",
            "tiny_best": False,
        },
    },
    {
        "title": "MerkleTrees",
        "subtitle": "input 17 · self-referential objects",
        "time": {
            "tiny": 2920.0,
            "other": 340.0,
            "other_label": "Java 20",
            "other_short": "Java 20",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 30.9,
            "other": 27.0,
            "other_label": "Rust (rustc -O)",
            "other_short": "Rust",
            "tiny_best": False,
        },
    },
    {
        "title": "Matrix add × mul",
        "subtitle": "N = 512 · flat int32 arrays",
        "time": {
            "tiny": 1850.0,
            "other": 90.0,
            "other_label": "C++ / Rust",
            "other_short": "C++ / Rust",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 7.9,
            "other": 5.6,
            "other_label": "C++ (vector)",
            "other_short": "C++",
            "tiny_best": False,
        },
    },
    {
        "title": "JSON SerDe — sample",
        "subtitle": "sample 5000 · parse + stringify",
        "time": {
            "tiny": 40.0,
            "other": 60.0,
            "other_label": "Bun 1.1.21",
            "other_short": "Bun 1.1.21",
            "tiny_best": True,
        },
        "mem": {
            "tiny": 9.4,
            "other": 19.6,
            "other_label": "Go 1.22.4",
            "other_short": "Go 1.22.4",
            "tiny_best": True,
        },
    },
    {
        "title": "JSON SerDe — canada",
        "subtitle": "canada 15 · 2.1 MB document",
        "time": {
            "tiny": 660.0,
            "other": 330.0,
            "other_label": "Bun 1.1.21",
            "other_short": "Bun 1.1.21",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 77.6,
            "other": 111.6,
            "other_label": "Go 1.22.4",
            "other_short": "Go 1.22.4",
            "tiny_best": True,
        },
    },
    {
        "title": "LRU cache",
        "subtitle": "1000 3000000 · direct-index O(1)",
        "time": {
            "tiny": 1170.0,
            "other": 150.0,
            "other_label": "Rust (rustc -O)",
            "other_short": "Rust",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 1.70,
            "other": 1.52,
            "other_label": "C++ (unordered_map)",
            "other_short": "C++",
            "tiny_best": False,
        },
    },
    {
        "title": "K-Nucleotide",
        "subtitle": "2500000_in · 25 MB FASTA",
        "time": {
            "tiny": 1690.0,
            "other": 200.0,
            "other_label": "Rust 8.rs",
            "other_short": "Rust",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 50.19,
            "other": 24.44,
            "other_label": "Rust 8.rs",
            "other_short": "Rust",
            "tiny_best": False,
        },
    },
    {
        "title": "HTTP Server",
        "subtitle": "3000 requests · kqueue / epoll",
        "time": {
            "tiny": 100.0,
            "other": 80.0,
            "other_label": "Rust axum/hyper",
            "other_short": "Rust axum",
            "tiny_best": False,
        },
        "mem": {
            "tiny": 1.9,
            "other": 10.2,
            "other_label": "C++ Boost.Beast",
            "other_short": "C++ Boost",
            "tiny_best": True,
        },
    },
]


JIT_SPEEDUPS = [
    ("BinaryTrees GC", 3.24),
    ("BinaryTrees raw", 12.1),
    ("NSieve", 4.39),
    ("Mandelbrot", 85.2),
    ("MerkleTrees", 2.11),
    ("Matrix", 4.85),
]


KMP_FLOW_CPU = [
    ("TinyJIT shared cache+JIT", 0.942),
    ("LuaJIT 2.1 (source)", 1.422),
    ("Bun 1.1.21", 2.321),
    ("Lua 5.4.6 (source)", 2.973),
    ("Node.js 24.8.0", 3.071),
    ("C (clang -O3)", 18.826),
    ("Zig 0.15.2", 27.432),
    ("Python 3.12 (source)", 36.141),
    ("Rust (rustc -O)", 50.861),
    ("Go 1.22.4", 163.808),
]

KMP_FLOW_MEM = [
    ("TinyJIT shared cache+JIT", 123.19),
    ("LuaJIT 2.1 (source)", 223.28),
    ("Lua 5.4.6 (source)", 290.91),
    ("Bun 1.1.21", 1309.89),
    ("Node.js 24.8.0", 1845.25),
    ("C (clang -O3)", 2167.56),
    ("Rust (rustc -O)", 4951.25),
    ("Zig 0.15.2", 5373.52),
    ("Go 1.22.4", 7268.33),
    ("Python 3.12 (source)", 9255.56),
]


STARTUP_MS = [
    ("TinyJIT Zygote IPC", 0.519),
    ("C (clang -O2)", 3.109),
    ("C++ (clang++ -O2)", 3.206),
    ("Rust (rustc -O)", 3.251),
    ("Go", 4.072),
    ("TinyJIT cold", 4.170),
    ("QuickJS", 4.844),
    ("Bun", 20.474),
    ("Python", 30.524),
    ("Node.js", 38.650),
    ("Java", 63.743),
]

TEMP_IO_MS = [
    ("TinyJIT IPC", 8.664),
    ("Rust", 12.156),
    ("TinyJIT cold", 12.799),
    ("Go", 12.874),
    ("QuickJS", 13.132),
    ("C++", 13.206),
    ("Bun", 27.421),
    ("Python", 43.725),
    ("Node.js", 49.659),
]

COMPILE_RUN = [
    # language, run_only_cpu_s, compile_run_cpu_s, run_only_mem_mib, compile_run_mem_mib
    ("C (clang -O3)", 0.122, 18.056, 40.30, 2178.36),
    ("Zig 0.15.2", 0.117, 27.647, 41.92, 4898.91),
    ("Rust (rustc -O)", 0.122, 50.247, 45.28, 4972.69),
    ("Go 1.22.4", 0.163, 163.636, 107.11, 7412.56),
]

TINYJIT_REF_CPU = 0.942
TINYJIT_REF_MEM = 123.19


def fmt_time_ms(v):
    if v >= 1000:
        return f"{v / 1000:.2f} s"
    return f"{v:.1f} ms" if v < 100 else f"{v:.0f} ms"


def fmt_mem(v):
    if v >= 1000:
        return f"{v:,.2f} MiB"
    return f"{v:.2f} MiB"


def style_card_axes(ax):
    ax.set_facecolor(CARD)
    for spine in ax.spines.values():
        spine.set_color(BORDER)
        spine.set_linewidth(0.8)
    ax.set_xticks([])
    ax.set_yticks([])


def draw_card_group(ax, y_head, y_tiny, y_other, title, spec, fmt):
    ax.text(
        0.015,
        y_head,
        title,
        fontsize=9.4,
        fontweight="bold",
        color=TEAL_DARK,
        va="center",
    )
    tiny_best = spec["tiny_best"]
    best_text = (
        "TinyJIT #1 — lowest"
        if tiny_best
        else f"best: {spec['other_label']}"
    )
    ax.text(
        1.265,
        y_head,
        best_text,
        fontsize=8.3,
        fontweight="bold",
        color=TEAL_DARK if tiny_best else "#465668",
        ha="right",
        va="center",
        bbox=dict(
            boxstyle="round,pad=0.24",
            facecolor=TEAL_BG if tiny_best else "#EEF2F6",
            edgecolor=TEAL if tiny_best else "#CBD5E1",
            linewidth=0.7,
        ),
    )
    x0 = 0.305
    maxw = 0.63
    maxv = max(spec["tiny"], spec["other"])
    rows = [
        (y_tiny, "TinyJIT", spec["tiny"], TEAL, True, tiny_best),
        (
            y_other,
            spec["other_short"],
            spec["other"],
            SLATE,
            False,
            not tiny_best,
        ),
    ]
    for y, label, value, color, is_tiny, is_best in rows:
        width = maxw * value / maxv
        ax.barh(
            y,
            width,
            left=x0,
            height=0.33,
            color=color,
            edgecolor="white",
            linewidth=0.5,
            zorder=3,
        )
        ax.text(
            0.288,
            y,
            label,
            fontsize=9.6,
            color=TEXT if is_tiny else "#3E4C5A",
            fontweight="bold" if is_tiny else "normal",
            ha="right",
            va="center",
        )
        ax.text(
            x0 + width + 0.016,
            y,
            fmt(value),
            fontsize=10.2,
            color=TEXT,
            fontweight="bold" if is_best else "normal",
            va="center",
        )


def draw_classic_card(ax, card):
    style_card_axes(ax)
    ax.set_xlim(0, 1.28)
    ax.set_ylim(0.82, 4.50)
    ax.text(
        0.015,
        4.34,
        card["title"],
        fontsize=15.4,
        fontweight="bold",
        color=TEXT,
        va="top",
    )
    ax.text(
        0.015,
        4.02,
        card["subtitle"],
        fontsize=9.8,
        color=MUTED,
        va="top",
    )
    draw_card_group(
        ax, 3.60, 3.16, 2.68, "TIME (lower is better)", card["time"], fmt_time_ms
    )
    ax.plot(
        [0.015, 1.265],
        [2.27, 2.27],
        color="#E8EDF2",
        linewidth=0.8,
        zorder=1,
    )
    draw_card_group(
        ax, 1.94, 1.50, 1.02, "PEAK RSS (lower is better)", card["mem"], fmt_mem
    )


def draw_jit_card(ax):
    style_card_axes(ax)
    ax.set_xlim(0.9, 190)
    ax.set_ylim(-0.8, 6.75)
    ax.set_xscale("log")
    ax.set_yticks(range(len(JIT_SPEEDUPS)))
    ax.set_yticklabels(
        [name for name, _ in JIT_SPEEDUPS], fontsize=10.0, color=TEXT
    )
    ax.set_xticks([1, 2, 5, 10, 20, 50, 100])
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}x"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.tick_params(axis="x", labelsize=9.0, colors="#4A5865", length=2.5)
    ax.tick_params(axis="y", length=0)
    ax.grid(axis="x", color=GRID, linewidth=0.7, zorder=0)
    for spine in ("top", "right", "left"):
        ax.spines[spine].set_visible(False)
    ax.spines["bottom"].set_color("#B8C2CC")
    vals = [v for _, v in JIT_SPEEDUPS]
    colors = [TEAL if v >= 10 else "#54B8A8" for v in vals]
    bars = ax.barh(
        range(len(vals)),
        vals,
        height=0.55,
        color=colors,
        edgecolor="white",
        linewidth=0.6,
        zorder=3,
    )
    for bar, value in zip(bars, vals):
        ax.text(
            value * 1.13,
            bar.get_y() + bar.get_height() / 2,
            f"{value:g}x",
            fontsize=10.0,
            fontweight="bold",
            color=TEXT,
            va="center",
        )
    ax.text(
        0.02,
        0.975,
        "JIT vs Interpreter — TinyJIT own speedup",
        transform=ax.transAxes,
        fontsize=14.2,
        fontweight="bold",
        color=TEXT,
        va="top",
    )
    ax.text(
        0.02,
        0.915,
        "higher is better · same machine · full process",
        transform=ax.transAxes,
        fontsize=9.4,
        color=MUTED,
        va="top",
    )


def draw_reading_card(ax):
    style_card_axes(ax)
    ax.set_xlim(0, 1)
    ax.set_ylim(0, 1)
    ax.text(
        0.035,
        0.965,
        "READING GUIDE & SCOPE",
        fontsize=11.8,
        fontweight="bold",
        color=TEAL_DARK,
        va="top",
    )
    bullets = [
        "Classic cards: TinyJIT (teal) vs fastest / lowest-RSS competitor.",
        "Classic wins: #1 peak RSS in 4/10; #1 time in 1/10.",
        "KMP-5000 flow: #1 CPU 0.942 s & #1 memory 123.19 MiB.",
        "Agent: Zygote IPC 0.519 ms; temp I/O 8.664 ms; RSS ~1.6–2 MiB.",
        "Scope: AOT wins pure compute; TinyJIT wins memory/startup/flow.",
    ]
    y = 0.83
    for bullet in bullets:
        wrapped = textwrap.wrap(bullet, width=74)
        for idx, wl in enumerate(wrapped):
            if idx == 0:
                ax.text(
                    0.035,
                    y,
                    "•",
                    fontsize=9.4,
                    color=TEAL,
                    va="top",
                    fontweight="bold",
                )
            ax.text(
                0.062,
                y,
                wl,
                fontsize=9.3,
                color=TEXT if idx == 0 else "#465668",
                va="top",
            )
            y -= 0.125
        y -= 0.045


def draw_log_bars(
    ax,
    rows,
    title,
    xlabel,
    fmt,
    ticks,
    xlim,
    badge,
):
    labels = [r[0] for r in rows]
    vals = [r[1] for r in rows]
    y = list(range(len(rows)))
    colors = [TEAL if i == 0 else PALE_BLUE for i in range(len(rows))]
    bars = ax.barh(
        y,
        vals,
        color=colors,
        height=0.62,
        edgecolor="white",
        linewidth=0.7,
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=11.2)
    ax.invert_yaxis()
    ax.set_xscale("log")
    ax.set_xlim(*xlim)
    ax.set_xticks(ticks)
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.tick_params(axis="x", labelsize=9.8, colors="#4A5865", length=3)
    ax.set_xlabel(xlabel, fontsize=10.6, labelpad=6, color="#334155")
    ax.set_title(title, fontsize=16.0, fontweight="bold", pad=10, loc="left", color=TEXT)
    ax.grid(axis="x", color=GRID, linewidth=0.7, zorder=0)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")
    for bar, value in zip(bars, vals):
        ax.text(
            value * 1.10,
            bar.get_y() + bar.get_height() / 2,
            fmt(value),
            va="center",
            ha="left",
            fontsize=10.8,
            color=TEXT,
            fontweight="bold" if value == vals[0] else "normal",
        )
    ax.text(
        0.985,
        0.965,
        badge,
        transform=ax.transAxes,
        ha="right",
        va="top",
        fontsize=9.6,
        fontweight="bold",
        color=TEAL_DARK,
        bbox=dict(
            boxstyle="round,pad=0.30",
            facecolor=TEAL_BG,
            edgecolor=TEAL,
            linewidth=0.8,
        ),
    )


def draw_small_log_panel(ax, rows, title, subtitle, xlabel, fmt, ticks, xlim, badge=None):
    labels = [r[0] for r in rows]
    vals = [r[1] for r in rows]
    y = list(range(len(rows)))
    colors = []
    for label in labels:
        if label.startswith("TinyJIT"):
            colors.append(TEAL)
        else:
            colors.append(PALE_BLUE)
    bars = ax.barh(
        y,
        vals,
        color=colors,
        height=0.58,
        edgecolor="white",
        linewidth=0.5,
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=9.9)
    ax.invert_yaxis()
    ax.set_xscale("log")
    ax.set_xlim(*xlim)
    ax.set_xticks(ticks)
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.tick_params(axis="x", labelsize=8.8, colors="#4A5865", length=2.5)
    ax.tick_params(axis="y", length=0)
    ax.set_xlabel(xlabel, fontsize=10.0, labelpad=5, color="#334155")
    ax.text(
        0.0,
        1.065,
        title,
        transform=ax.transAxes,
        fontsize=15.4,
        fontweight="bold",
        color=TEXT,
        va="bottom",
    )
    ax.text(
        0.0,
        1.008,
        subtitle,
        transform=ax.transAxes,
        fontsize=9.4,
        color=MUTED,
        va="bottom",
    )
    ax.grid(axis="x", color=GRID, linewidth=0.6, zorder=0)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")
    for bar, value in zip(bars, vals):
        ax.text(
            value * 1.10,
            bar.get_y() + bar.get_height() / 2,
            fmt(value),
            va="center",
            ha="left",
            fontsize=9.5,
            color=TEXT,
            fontweight="bold" if value == vals[0] else "normal",
        )
    if badge is not None:
        ax.text(
            0.985,
            0.965,
            badge,
            transform=ax.transAxes,
            ha="right",
            va="top",
            fontsize=9.2,
            fontweight="bold",
            color=TEAL_DARK,
            bbox=dict(
                boxstyle="round,pad=0.26",
                facecolor=TEAL_BG,
                edgecolor=TEAL,
                linewidth=0.7,
            ),
        )


def draw_compile_run_panel(ax, mode, ref, ref_fmt, ref_label, title, subtitle, xlabel, fmt, ticks, xlim):
    rows = COMPILE_RUN
    short_labels = {
        "C (clang -O3)": "C -O3",
        "Zig 0.15.2": "Zig 0.15",
        "Rust (rustc -O)": "Rust -O",
        "Go 1.22.4": "Go 1.22",
    }
    y = list(range(len(rows)))
    h = 0.30
    if mode == "cpu":
        run_vals = [r[1] for r in rows]
        full_vals = [r[2] for r in rows]
    else:
        run_vals = [r[3] for r in rows]
        full_vals = [r[4] for r in rows]
    run_bars = ax.barh(
        [i - h / 2 for i in y],
        run_vals,
        height=h,
        color=BLUE,
        edgecolor="white",
        linewidth=0.5,
        label="Run only",
        zorder=3,
    )
    full_bars = ax.barh(
        [i + h / 2 for i in y],
        full_vals,
        height=h,
        color=SLATE,
        edgecolor="white",
        linewidth=0.5,
        label="Compile + run",
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels([short_labels[r[0]] for r in rows], fontsize=11.2)
    ax.invert_yaxis()
    ax.set_ylim(len(rows) - 0.38, -1.03)
    ax.set_xscale("log")
    ax.set_xlim(*xlim)
    ax.set_xticks(ticks)
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}"))
    ax.xaxis.set_minor_locator(mticker.NullLocator())
    ax.tick_params(axis="x", labelsize=8.8, colors="#4A5865", length=2.5)
    ax.tick_params(axis="y", length=0)
    ax.set_xlabel(xlabel, fontsize=10.0, labelpad=5, color="#334155")
    ax.text(
        0.0,
        1.075,
        title,
        transform=ax.transAxes,
        fontsize=15.4,
        fontweight="bold",
        color=TEXT,
        va="bottom",
    )
    ax.text(
        0.0,
        1.012,
        subtitle,
        transform=ax.transAxes,
        fontsize=9.4,
        color=MUTED,
        va="bottom",
    )
    ax.grid(axis="x", color=GRID, linewidth=0.6, zorder=0)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")
    for bar, value in zip(run_bars, run_vals):
        ax.text(
            value * 1.10,
            bar.get_y() + bar.get_height() / 2,
            fmt(value),
            va="center",
            ha="left",
            fontsize=9.0,
            color="#1D4ED8",
            fontweight="bold",
        )
    for bar, value in zip(full_bars, full_vals):
        ax.text(
            value * 1.10,
            bar.get_y() + bar.get_height() / 2,
            fmt(value),
            va="center",
            ha="left",
            fontsize=9.0,
            color="#334E6F",
            fontweight="bold",
        )
    ax.axvline(ref, color=TEAL_DARK, linestyle="--", linewidth=1.15, zorder=5)
    ax.text(
        ref * 1.07,
        -0.74,
        ref_label,
        color=TEAL_DARK,
        fontsize=9.4,
        fontweight="bold",
        ha="left",
        va="center",
    )


def section_header(ax, number, title, subtitle):
    ax.axis("off")
    ax.text(
        0.0,
        0.66,
        number,
        fontsize=18,
        fontweight="bold",
        color=TEAL,
        va="center",
    )
    ax.text(
        0.032,
        0.64,
        title,
        fontsize=21.5,
        fontweight="bold",
        color=TEXT,
        va="center",
    )
    ax.text(
        0.032,
        0.12,
        subtitle,
        fontsize=10.4,
        color=MUTED,
        va="center",
    )


def _legacy_main():
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "axes.edgecolor": "#B8C2CC",
            "axes.labelcolor": TEXT,
            "text.color": TEXT,
            "xtick.color": "#4A5865",
            "ytick.color": TEXT,
        }
    )

    fig = plt.figure(figsize=(20.5, 31.5), dpi=165)
    fig.patch.set_facecolor(BG)
    master = fig.add_gridspec(
        5,
        1,
        height_ratios=[1.55, 9.7, 8.6, 7.0, 0.85],
        hspace=0.20,
        left=0.032,
        right=0.988,
        top=0.975,
        bottom=0.022,
    )

    # ------------------------------------------------------------------ header
    ax_head = fig.add_subplot(master[0])
    ax_head.axis("off")
    ax_head.text(
        0.0,
        0.90,
        "TinyJIT — All-Scenario Benchmark Summary",
        fontsize=27,
        fontweight="bold",
        color=TEXT,
        va="top",
    )
    ax_head.text(
        0.0,
        0.49,
        "TinyJIT vs 25+ implementations across classic, whole-flow, startup and agent-I/O workloads · "
        "Apple M1 Pro (10 cores, 32 GB), macOS 26.5 arm64 · measurements 2026-12-24 – 26",
        fontsize=10.8,
        color=MUTED,
        va="center",
    )
    pills = [
        ("#1 of 10", "KMP-5000 whole-flow total CPU"),
        ("#1 of 10", "KMP-5000 whole-flow total memory"),
        ("4 / 10", "classic cards with lowest peak RSS"),
        ("0.519 ms", "Zygote IPC median startup"),
    ]
    pill_x = [0.0, 0.255, 0.515, 0.745]
    for x, (big, small) in zip(pill_x, pills):
        ax_head.text(
            x,
            0.05,
            f"{big}  ·  {small}",
            fontsize=8.9,
            fontweight="bold",
            color=TEAL_DARK,
            va="center",
            bbox=dict(
                boxstyle="round,pad=0.34",
                facecolor=TEAL_BG,
                edgecolor="#B7E4DC",
                linewidth=0.8,
            ),
        )

    # -------------------------------------------------------------- section 01
    sub1 = master[1].subgridspec(2, 1, height_ratios=[0.47, 9.2], hspace=0.04)
    ax_s1 = fig.add_subplot(sub1[0])
    section_header(
        ax_s1,
        "01",
        "Classic & application scenarios — TinyJIT vs best competitor",
        "Each card: TinyJIT (teal) vs the fastest-time and lowest-peak-RSS competitor in that scenario; "
        "bars are normalized within each pair, actual values printed at bar end.",
    )
    cards = sub1[1].subgridspec(3, 4, hspace=0.28, wspace=0.20)
    for i, card in enumerate(CLASSIC_CARDS):
        ax = fig.add_subplot(cards[i // 4, i % 4])
        draw_classic_card(ax, card)
    ax_jit = fig.add_subplot(cards[2, 2])
    draw_jit_card(ax_jit)
    ax_guide = fig.add_subplot(cards[2, 3])
    draw_reading_card(ax_guide)

    # -------------------------------------------------------------- section 02
    sub2 = master[2].subgridspec(
        3, 1, height_ratios=[0.58, 6.65, 0.65], hspace=0.25
    )
    ax_s2 = fig.add_subplot(sub2[0])
    section_header(
        ax_s2,
        "02",
        "KMP-5000 whole-flow — TinyJIT shared cache + JIT vs 9 languages",
        "5000-function package · 30 concurrent clients · 5000 calls to kmp_000 · full package build/load + compile + run flow · "
        "CPU = user+sys total of entire flow; memory = sum of per-process peak RSS (upper bound, shared pages counted per process).",
    )
    kmp_axes = sub2[1].subgridspec(1, 2, wspace=0.72)
    ax_kcpu = fig.add_subplot(kmp_axes[0, 0])
    ax_kmem = fig.add_subplot(kmp_axes[0, 1])
    draw_log_bars(
        ax_kcpu,
        KMP_FLOW_CPU,
        "Total CPU time — whole flow (lower is better)",
        "Total CPU (s, log scale)",
        lambda v: f"{v:.3f} s" if v < 10 else f"{v:.1f} s",
        [0.5, 1, 2, 5, 10, 20, 50, 100, 200],
        (0.5, 560),
        "TINYJIT #1 / 10 — 0.942 s",
    )
    draw_log_bars(
        ax_kmem,
        KMP_FLOW_MEM,
        "Total process memory — whole flow (lower is better)",
        "Total memory, sum of peak RSS (MiB, log scale)",
        fmt_mem,
        [80, 200, 500, 1000, 3000, 10000],
        (80, 28000),
        "TINYJIT #1 / 10 — 123.19 MiB",
    )
    ax_note2 = fig.add_subplot(sub2[2])
    ax_note2.axis("off")
    ax_note2.text(
        0.0,
        0.55,
        "Shared cache impact vs TinyJIT standalone:  "
        "KMP-100 tiny package  CPU −2.5% / sum RSS −7.6%   ·   "
        "KMP-500  CPU −29.7% / sum RSS −70.2%   ·   "
        "KMP-5000 exact-partition  CPU −78.4% / sum RSS −85.2%\n"
        "KMP-5000 whole-flow  CPU −87.4% / total memory −93.3% / peak concurrent memory −94.6%   ·   "
        "KMP-5000 whole-flow (latest):  TinyJIT 0.942 s CPU · 123.19 MiB total memory (both #1 of 10)",
        fontsize=8.55,
        color="#334155",
        va="center",
        linespacing=1.5,
    )

    # -------------------------------------------------------------- section 03
    sub3 = master[3].subgridspec(
        3, 1, height_ratios=[0.62, 4.95, 0.8], hspace=0.35
    )
    ax_s3 = fig.add_subplot(sub3[0])
    section_header(
        ax_s3,
        "03",
        "Agent runtime — startup, file I/O and compile-vs-run",
        "Latency measured end-to-end (lower is better); compile-vs-run compares 30 built task binaries (run-only) with full package build + compile/link + run; "
        "TinyJIT reference is its full KMP-5000 flow.",
    )
    ax_s3.legend(
        handles=[
            Patch(facecolor=BLUE, label="Run only (30 tasks)"),
            Patch(facecolor=SLATE, label="Compile + run (full flow)"),
            Line2D(
                [0],
                [0],
                color=TEAL_DARK,
                linestyle="--",
                linewidth=1.3,
                label="TinyJIT full flow reference",
            ),
        ],
        loc="upper right",
        bbox_to_anchor=(1.0, 0.92),
        ncol=3,
        frameon=True,
        facecolor="white",
        edgecolor="#CBD5E1",
        fontsize=8.0,
    )
    s3_axes = sub3[1].subgridspec(1, 4, wspace=0.42)
    ax_start = fig.add_subplot(s3_axes[0, 0])
    ax_temp = fig.add_subplot(s3_axes[0, 1])
    ax_cpu = fig.add_subplot(s3_axes[0, 2])
    ax_mem = fig.add_subplot(s3_axes[0, 3])
    draw_small_log_panel(
        ax_start,
        STARTUP_MS,
        "Startup: info + /etc/hosts",
        "median latency · ms (log)",
        "Latency (ms, log scale)",
        lambda v: f"{v:.3f} ms" if v < 10 else f"{v:.1f} ms",
        [0.4, 1, 3, 10, 30, 100],
        (0.35, 180),
        badge="TINYJIT #1",
    )
    draw_small_log_panel(
        ax_temp,
        TEMP_IO_MS,
        "temp: 100 file write+read",
        "end-to-end · ms (log)",
        "Latency (ms, log scale)",
        lambda v: f"{v:.2f} ms",
        [7, 10, 15, 20, 30, 50, 70],
        (5.8, 90),
        badge="TINYJIT #1",
    )
    draw_compile_run_panel(
        ax_cpu,
        "cpu",
        TINYJIT_REF_CPU,
        lambda v: f"{v:.3f} s",
        "TinyJIT full flow: 0.942 s",
        "C/Zig/Rust/Go — CPU",
        "run-only vs compile+run · s (log)",
        "CPU time (s, log scale)",
        lambda v: f"{v:.3f} s" if v < 1 else f"{v:.1f} s",
        [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200],
        (0.07, 600),
    )
    draw_compile_run_panel(
        ax_mem,
        "mem",
        TINYJIT_REF_MEM,
        lambda v: f"{v:.2f} MiB",
        "TinyJIT full flow: 123.19 MiB",
        "C/Zig/Rust/Go — Total memory",
        "run-only vs compile+run · MiB (log)",
        "Total memory, sum peak RSS (MiB, log)",
        lambda v: f"{v:.2f} MiB" if v < 100 else f"{v:,.1f} MiB",
        [30, 50, 100, 200, 500, 1000, 2000, 5000, 10000],
        (24, 25000),
    )
    ax_note3 = fig.add_subplot(sub3[2])
    ax_note3.axis("off")
    ax_note3.text(
        0.0,
        0.55,
        "Compile+run vs run-only (C/Zig/Rust/Go):  CPU 148–1002× · total memory 54–117×.   "
        "TinyJIT full flow vs native compile+run: 19.2–173.8× less CPU / 17.7–60.2× less total memory.\n"
        "Native run-only is faster/smaller than TinyJIT full flow (CPU 5.8–8.0× lower, total memory 1.15–3.06× lower).   "
        "temp 100 I/O RSS: TinyJIT parent 1.61 MiB · cold 1.92 · C++ 1.42 · Rust 1.56 · Node 42.89 MiB.",
        fontsize=8.4,
        color="#334155",
        va="center",
        linespacing=1.5,
    )

    # ------------------------------------------------------------------ footer
    ax_foot = fig.add_subplot(master[4])
    ax_foot.axis("off")
    footer = (
        textwrap.fill(
            "Notes: classic cards use wall-time best & peak RSS from the corresponding reports; "
            "TinyJIT raw BinaryTrees uses raw_ptr/raw_slice JIT; KMP whole-flow uses CPU total "
            "(user+sys) & sum of per-process peak RSS; startup uses median, temp I/O uses median; "
            "shared pages are counted per process in RSS sums (upper bound). Different workloads/rounds "
            "are not one simultaneous run. NBody 1000: TinyJIT-only record 30 ms JIT / 2.7 MB "
            "(no multi-language table persisted).",
            width=300,
        )
        + "\n"
        + textwrap.fill(
            "Sources: bench/BENCHMARK_SUMMARY_ALL.md and bench/results/*; full detail charts: "
            "TINYJIT_ADVANTAGE.png, TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png. "
            "Generated by bench/benchmark_all_scenarios.py.",
            width=300,
        )
    )
    ax_foot.text(
        0.0,
        0.62,
        footer,
        fontsize=7.2,
        color="#6B7A8C",
        va="top",
        linespacing=1.55,
    )

    fig.savefig(OUT_PNG, bbox_inches="tight", facecolor=fig.get_facecolor())
    fig.savefig(OUT_SVG, bbox_inches="tight", facecolor=fig.get_facecolor())
    plt.close(fig)
    print(OUT_PNG)
    print(OUT_SVG)


def main():
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "axes.edgecolor": "#B8C2CC",
            "axes.labelcolor": TEXT,
            "text.color": TEXT,
            "xtick.color": "#4A5865",
            "ytick.color": TEXT,
        }
    )
    # Tall, narrow, mostly single-column layout: big fonts, no dense
    # multi-column stacking. All vertical positions are laid out in inches.
    W_IN = 13.6
    M_L = 0.55
    M_R = 0.45
    CONTENT_W = W_IN - M_L - M_R
    GAP_X = 0.22
    CARD_W = (CONTENT_W - GAP_X) / 2.0

    pos = {}
    y = 0.45

    def put(key, x, yy, w, h):
        pos[key] = (x, yy, w, h)

    put("header", M_L, y, CONTENT_W, 1.55)
    y += 1.55 + 0.35
    put("sec1_header", M_L, y, CONTENT_W, 0.65)
    y += 0.65 + 0.15

    card_h = 2.25
    gap_y = 0.16
    for i in range(len(CLASSIC_CARDS)):
        col = i % 2
        row = i // 2
        put(
            f"card{i}",
            M_L + col * (CARD_W + GAP_X),
            y + row * (card_h + gap_y),
            CARD_W,
            card_h,
        )
    y += 5 * card_h + 4 * gap_y + 0.22
    put("jit", M_L, y, CARD_W, 2.65)
    put("guide", M_L + CARD_W + GAP_X, y, CARD_W, 2.65)
    y += 2.65 + 0.65

    put("sec2_header", M_L, y, CONTENT_W, 0.65)
    y += 0.65 + 0.85
    put("kmp_cpu", M_L + 1.85, y, CONTENT_W - 1.85, 4.25)
    y += 4.25 + 0.95
    put("kmp_mem", M_L + 1.85, y, CONTENT_W - 1.85, 4.25)
    y += 4.25 + 0.55
    put("note2", M_L, y, CONTENT_W, 1.15)
    y += 1.15 + 0.65

    put("sec3_header", M_L, y, CONTENT_W, 0.65)
    y += 0.65 + 0.15
    put("sec3_legend", M_L, y, CONTENT_W, 0.35)
    y += 0.35 + 0.65
    put("startup", M_L + 1.45, y, CONTENT_W - 1.45, 3.40)
    y += 3.40 + 0.95
    put("temp", M_L + 1.00, y, CONTENT_W - 1.00, 2.90)
    y += 2.90 + 0.95
    put("comp_cpu", M_L + 0.75, y, CONTENT_W - 0.75, 2.65)
    y += 2.65 + 0.95
    put("comp_mem", M_L + 0.75, y, CONTENT_W - 0.75, 2.65)
    y += 2.65 + 0.60
    put("note3", M_L, y, CONTENT_W, 1.10)
    y += 1.10 + 0.55
    put("footer", M_L, y, CONTENT_W, 0.85)
    y += 0.85 + 0.30
    H_IN = y

    fig = plt.figure(figsize=(W_IN, H_IN), dpi=150)
    fig.patch.set_facecolor(BG)

    def add_ax(key):
        x, yy, w, h = pos[key]
        return fig.add_axes(
            [x / W_IN, 1.0 - (yy + h) / H_IN, w / W_IN, h / H_IN]
        )

    # ------------------------------------------------------------------ header
    ax_head = add_ax("header")
    ax_head.axis("off")
    ax_head.text(
        0.0,
        0.92,
        "TinyJIT — All-Scenario Benchmark Summary",
        fontsize=29,
        fontweight="bold",
        color=TEXT,
        va="top",
    )
    ax_head.text(
        0.0,
        0.50,
        "TinyJIT vs 25+ implementations across classic, whole-flow, startup and agent-I/O workloads",
        fontsize=11.4,
        color=MUTED,
        va="center",
    )
    ax_head.text(
        0.0,
        0.29,
        "Apple M1 Pro (10 cores, 32 GB) · macOS 26.5 arm64 · measurements 2026-12-24 – 26",
        fontsize=10.4,
        color=MUTED,
        va="center",
    )
    pills = [
        ("#1 of 10", "KMP-5000 whole-flow CPU"),
        ("#1 of 10", "KMP-5000 whole-flow memory"),
        ("4 / 10", "classic lowest peak RSS"),
        ("0.519 ms", "Zygote IPC median startup"),
    ]
    pill_x = [0.0, 0.255, 0.51, 0.76]
    for x, (big, small) in zip(pill_x, pills):
        ax_head.text(
            x,
            0.045,
            f"{big}  ·  {small}",
            fontsize=9.4,
            fontweight="bold",
            color=TEAL_DARK,
            va="center",
            bbox=dict(
                boxstyle="round,pad=0.34",
                facecolor=TEAL_BG,
                edgecolor="#B7E4DC",
                linewidth=0.8,
            ),
        )

    # -------------------------------------------------------------- section 01
    section_header(
        add_ax("sec1_header"),
        "01",
        "Classic & application scenarios — TinyJIT vs best competitor",
        "Each card: TinyJIT (teal) vs fastest-time and lowest-peak-RSS competitor; "
        "bars normalized within pair, actual values printed.",
    )
    for i, card in enumerate(CLASSIC_CARDS):
        draw_classic_card(add_ax(f"card{i}"), card)
    draw_jit_card(add_ax("jit"))
    draw_reading_card(add_ax("guide"))

    # -------------------------------------------------------------- section 02
    section_header(
        add_ax("sec2_header"),
        "02",
        "KMP-5000 whole-flow — TinyJIT shared cache + JIT vs 9 languages",
        "5000-function package · 30 clients · full build/load + compile + run · "
        "CPU = user+sys of entire flow · memory = sum of peak RSS (upper bound).",
    )
    draw_log_bars(
        add_ax("kmp_cpu"),
        KMP_FLOW_CPU,
        "Total CPU time — whole flow (lower is better)",
        "Total CPU (s, log scale)",
        lambda v: f"{v:.3f} s" if v < 10 else f"{v:.1f} s",
        [0.5, 1, 2, 5, 10, 20, 50, 100, 200],
        (0.5, 560),
        "TINYJIT #1 / 10 — 0.942 s",
    )
    draw_log_bars(
        add_ax("kmp_mem"),
        KMP_FLOW_MEM,
        "Total process memory — whole flow (lower is better)",
        "Total memory, sum of peak RSS (MiB, log scale)",
        fmt_mem,
        [80, 200, 500, 1000, 3000, 10000],
        (80, 28000),
        "TINYJIT #1 / 10 — 123.19 MiB",
    )
    ax_note2 = add_ax("note2")
    style_card_axes(ax_note2)
    ax_note2.set_xlim(0, 1)
    ax_note2.set_ylim(0, 1)
    ax_note2.text(
        0.018,
        0.88,
        "Shared cache impact vs TinyJIT standalone",
        fontsize=11.8,
        fontweight="bold",
        color=TEAL_DARK,
        va="top",
    )
    ax_note2.text(
        0.018,
        0.62,
        "• KMP-100: CPU −2.5% / sum RSS −7.6%     • KMP-500: CPU −29.7% / sum RSS −70.2%",
        fontsize=10.2,
        color="#334155",
        va="center",
    )
    ax_note2.text(
        0.018,
        0.40,
        "• KMP-5000 exact-partition: CPU −78.4% / sum RSS −85.2%     "
        "• KMP-5000 whole-flow: CPU −87.4% / total memory −93.3% / peak concurrent −94.6%",
        fontsize=10.2,
        color="#334155",
        va="center",
    )
    ax_note2.text(
        0.018,
        0.18,
        "• Latest whole-flow: TinyJIT 0.942 s CPU · 123.19 MiB total memory · 98.06 MiB peak concurrent (CPU & total memory #1 of 10)",
        fontsize=10.2,
        color="#334155",
        va="center",
    )

    # -------------------------------------------------------------- section 03
    ax_s3 = add_ax("sec3_header")
    section_header(
        ax_s3,
        "03",
        "Agent runtime — startup, I/O & compile-vs-run",
        "End-to-end latency (lower is better); compile-vs-run compares 30 built binaries "
        "(run-only) with full package build + compile/link + run.",
    )
    ax_leg = add_ax("sec3_legend")
    ax_leg.axis("off")
    ax_leg.legend(
        handles=[
            Patch(facecolor=BLUE, label="Run only (30 tasks)"),
            Patch(facecolor=SLATE, label="Compile + run (full flow)"),
            Line2D(
                [0],
                [0],
                color=TEAL_DARK,
                linestyle="--",
                linewidth=1.4,
                label="TinyJIT full flow reference",
            ),
        ],
        loc="center left",
        bbox_to_anchor=(0.0, 0.50),
        ncol=3,
        frameon=False,
        fontsize=9.8,
    )
    draw_small_log_panel(
        add_ax("startup"),
        STARTUP_MS,
        "Startup: info + /etc/hosts (median latency)",
        "log scale · lower is better",
        "Latency (ms, log scale)",
        lambda v: f"{v:.3f} ms" if v < 10 else f"{v:.1f} ms",
        [0.4, 1, 3, 10, 30, 100],
        (0.35, 180),
        badge="TINYJIT #1",
    )
    draw_small_log_panel(
        add_ax("temp"),
        TEMP_IO_MS,
        "temp: 100 random-number file write+read cycles (median latency)",
        "end-to-end · log scale · lower is better",
        "Latency (ms, log scale)",
        lambda v: f"{v:.2f} ms",
        [7, 10, 15, 20, 30, 50, 70],
        (5.8, 90),
        badge="TINYJIT #1",
    )
    draw_compile_run_panel(
        add_ax("comp_cpu"),
        "cpu",
        TINYJIT_REF_CPU,
        lambda v: f"{v:.3f} s",
        "TinyJIT full flow: 0.942 s",
        "C / Zig / Rust / Go — CPU time",
        "run-only vs compile+run · log scale · lower is better",
        "CPU time (s, log scale)",
        lambda v: f"{v:.3f} s" if v < 1 else f"{v:.1f} s",
        [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200],
        (0.07, 600),
    )
    draw_compile_run_panel(
        add_ax("comp_mem"),
        "mem",
        TINYJIT_REF_MEM,
        lambda v: f"{v:.2f} MiB",
        "TinyJIT full flow: 123.19 MiB",
        "C / Zig / Rust / Go — Total process memory",
        "run-only vs compile+run · log scale · lower is better",
        "Total memory, sum of peak RSS (MiB, log)",
        lambda v: f"{v:.2f} MiB" if v < 100 else f"{v:,.1f} MiB",
        [30, 50, 100, 200, 500, 1000, 2000, 5000, 10000],
        (24, 25000),
    )
    ax_note3 = add_ax("note3")
    style_card_axes(ax_note3)
    ax_note3.set_xlim(0, 1)
    ax_note3.set_ylim(0, 1)
    ax_note3.text(
        0.018,
        0.86,
        "• Compile+run vs run-only (C/Zig/Rust/Go): CPU 148–1002× · total memory 54–117×.",
        fontsize=9.8,
        color="#334155",
        va="center",
    )
    ax_note3.text(
        0.018,
        0.62,
        "• TinyJIT full flow vs native compile+run: 19.2–173.8× less CPU / 17.7–60.2× less total memory.",
        fontsize=9.8,
        color="#334155",
        va="center",
    )
    ax_note3.text(
        0.018,
        0.38,
        "• Native run-only is faster/smaller than TinyJIT full flow "
        "(CPU 5.8–8.0× lower, total memory 1.15–3.06× lower).",
        fontsize=9.8,
        color="#334155",
        va="center",
    )
    ax_note3.text(
        0.018,
        0.14,
        "• temp 100 I/O RSS: TinyJIT parent 1.61 MiB · cold 1.92 · C++ 1.42 · Rust 1.56 · "
        "QuickJS 2.14 · Python 15.67 · Bun 26.84 · Node 42.89 MiB",
        fontsize=9.8,
        color="#334155",
        va="center",
    )

    # ------------------------------------------------------------------ footer
    ax_foot = add_ax("footer")
    ax_foot.axis("off")
    footer = (
        textwrap.fill(
            "Notes: classic cards use wall-time best & peak RSS from the corresponding reports; "
            "TinyJIT raw BinaryTrees uses raw_ptr/raw_slice JIT; KMP whole-flow uses CPU total "
            "(user+sys) & sum of per-process peak RSS; startup and temp I/O use median latency; "
            "shared pages are counted per process in RSS sums (upper bound). Different workloads/rounds "
            "are not one simultaneous run. NBody 1000: TinyJIT-only record 30 ms JIT / 2.7 MB "
            "(no multi-language table persisted).",
            width=182,
        )
        + "\n"
        + textwrap.fill(
            "Sources: bench/BENCHMARK_SUMMARY_ALL.md and bench/results/*; detail charts: "
            "TINYJIT_ADVANTAGE.png, TINYJIT_ADVANTAGE_COMPILE_VS_RUN.png. "
            "Generated by bench/benchmark_all_scenarios.py.",
            width=182,
        )
    )
    ax_foot.text(
        0.0,
        0.95,
        footer,
        fontsize=8.8,
        color="#6B7A8C",
        va="top",
        linespacing=1.5,
    )

    fig.savefig(OUT_PNG, bbox_inches="tight", pad_inches=0.12, facecolor=fig.get_facecolor())
    fig.savefig(OUT_SVG, bbox_inches="tight", pad_inches=0.12, facecolor=fig.get_facecolor())
    plt.close(fig)
    print(OUT_PNG)
    print(OUT_SVG)


if __name__ == "__main__":
    main()
