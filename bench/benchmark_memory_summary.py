#!/usr/bin/env python3
"""Generate the BinaryTrees peak-RSS comparison chart.

Data source: bench/BINARYTREES.md (Apple M1 Pro, macOS 26.5 arm64).
TinyJIT uses the raw_ptr/raw_slice JIT mode, which keeps tree nodes in a
non-GC raw arena and avoids per-node GC heap objects.
"""

import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_PNG = os.path.join(ROOT, "bench", "BENCHMARK_MEMORY_SUMMARY.png")
OUT_SVG = os.path.join(ROOT, "bench", "BENCHMARK_MEMORY_SUMMARY.svg")


DATA = {
    15: [
        ("TinyJIT raw_ptr/raw_slice", 3.30),
        ("C++ (clang++ -O3)", 3.36),
        ("Rust (rustc -O)", 3.62),
        ("Go 1.22.4", 11.50),
        ("Python 3.12", 19.10),
        ("QuickJS", 27.09),
        ("Bun 1.1.21", 67.22),
        ("Node.js 24.8", 69.77),
    ],
    18: [
        ("TinyJIT raw_ptr/raw_slice", 10.39),
        ("C++ (clang++ -O3)", 17.45),
        ("Rust (rustc -O)", 17.69),
        ("Go 1.22.4", 42.30),
        ("Python 3.12", 47.10),
        ("Bun 1.1.21", 151.66),
        ("QuickJS", 230.52),
        ("Node.js 24.8", 437.31),
    ],
}


def draw_panel(ax, depth, rows):
    labels = [name for name, _ in rows]
    values = [value for _, value in rows]
    y = list(range(len(rows)))

    colors = []
    for name, _ in rows:
        if name.startswith("TinyJIT"):
            colors.append("#0E9F8A")
        elif name.startswith("C++") or name.startswith("Rust"):
            colors.append("#4C6A92")
        else:
            colors.append("#9AA7B4")

    bars = ax.barh(
        y,
        values,
        color=colors,
        height=0.64,
        edgecolor="white",
        linewidth=0.8,
        zorder=3,
    )
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=10.5)
    ax.invert_yaxis()
    ax.set_xscale("log")
    ax.set_xlim(2.4, 720)
    ax.xaxis.set_major_formatter(mticker.FuncFormatter(lambda v, _: f"{v:g}"))
    ax.set_xticks([3, 10, 30, 100, 300, 700])
    ax.set_xlabel("Peak RSS (MB, log scale)", fontsize=10.5, labelpad=8)
    ax.set_title(
        f"BinaryTrees depth {depth} - Peak RSS (lower is better)",
        fontsize=14,
        fontweight="bold",
        pad=12,
        loc="left",
    )
    ax.grid(axis="x", color="#DDE3EA", linewidth=0.8, zorder=0)
    ax.grid(axis="y", visible=False)
    for spine in ("top", "right"):
        ax.spines[spine].set_visible(False)
    ax.spines["left"].set_color("#B8C2CC")
    ax.spines["bottom"].set_color("#B8C2CC")

    for bar, value in zip(bars, values):
        ax.text(
            bar.get_width() * 1.08,
            bar.get_y() + bar.get_height() / 2,
            f"{value:.2f} MB",
            va="center",
            ha="left",
            fontsize=10,
            color="#24313D",
            fontweight="bold" if value < 11 else "normal",
        )

    # Keep the "lowest" badge in the empty upper-right corner of each panel.
    ax.text(
        0.975,
        0.965,
        "LOWEST PEAK RSS",
        transform=ax.transAxes,
        ha="right",
        va="top",
        fontsize=9.5,
        color="#0B7D6D",
        fontweight="bold",
        bbox=dict(
            boxstyle="round,pad=0.36",
            facecolor="#E6F7F3",
            edgecolor="#0E9F8A",
            linewidth=0.9,
        ),
    )


def main():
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

    fig, axes = plt.subplots(
        1,
        2,
        figsize=(16.5, 8.6),
        dpi=220,
        gridspec_kw={"wspace": 0.62},
    )
    fig.patch.set_facecolor("#F8FAFC")

    for ax, depth in zip(axes, (15, 18)):
        ax.set_facecolor("#FFFFFF")
        draw_panel(ax, depth, DATA[depth])

    fig.suptitle(
        "TinyJIT Benchmark Memory Summary",
        fontsize=23,
        fontweight="bold",
        x=0.055,
        y=0.985,
        ha="left",
        color="#102A43",
    )
    fig.text(
        0.055,
        0.915,
        "BinaryTrees peak RSS on Apple M1 Pro (macOS 26.5, arm64): "
        "TinyJIT raw_ptr/raw_slice has the lowest peak RSS in both measured depths",
        fontsize=12.2,
        color="#4A5865",
        ha="left",
    )
    fig.text(
        0.055,
        0.025,
        "Metric: maximum resident set size (lower is better).  "
        "TinyJIT uses raw_ptr/raw_slice (non-GC raw arena) JIT mode.  "
        "Source: bench/BINARYTREES.md (raw comparison + same-machine Go/Python runs).  "
        "Scope: BinaryTrees peak RSS, not a claim about every workload.",
        fontsize=8.7,
        color="#65758B",
        ha="left",
    )
    fig.subplots_adjust(
        left=0.145,
        right=0.985,
        top=0.855,
        bottom=0.115,
        wspace=0.76,
    )
    fig.savefig(OUT_PNG, bbox_inches="tight", facecolor=fig.get_facecolor())
    fig.savefig(OUT_SVG, bbox_inches="tight", facecolor=fig.get_facecolor())
    plt.close(fig)
    print(OUT_PNG)
    print(OUT_SVG)


if __name__ == "__main__":
    main()
