"""Draws the charts of the worker mode benchmark from results.csv.

python3 charts.py  (next to results.csv; writes rps.svg, p99.svg, memory.svg)
"""
import csv
import os

import matplotlib

matplotlib.use("svg")
import matplotlib.pyplot as plt  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
MODES = [
    ("classic", "classic FPM, 8 children", "#257de0"),
    ("w1", "worker, concurrency 1, 8 children", "#f47230"),
    ("w32", "worker, concurrency 32, 2 children", "#00b894"),
]
CASES = [
    ("plain", "-", "no database"),
    ("sleep", "mysql", "MySQL\n1 query of 5 ms"),
    ("sleep", "pgsql", "PostgreSQL\n1 query of 5 ms"),
    ("pk", "mysql", "MySQL\n5 key selects"),
    ("pk", "pgsql", "PostgreSQL\n5 key selects"),
]
TEXT = "#191919"
TEXT_SECONDARY = "#666666"
GRID = "#e6e6e6"


def load():
    with open(os.path.join(HERE, "results.csv")) as f:
        return {(r["mode"], r["endpoint"], r["db"]): r for r in csv.DictReader(f)}


def style(ax, ylabel):
    ax.set_ylabel(ylabel, color=TEXT_SECONDARY)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.spines["bottom"].set_color(GRID)
    ax.tick_params(colors=TEXT_SECONDARY, length=0)


def grouped(results, column, ylabel, title, filename, fmt):
    fig, ax = plt.subplots(figsize=(10, 4.6))
    width = 0.26
    for i, (mode, label, color) in enumerate(MODES):
        xs = [c + (i - 1) * (width + 0.02) for c in range(len(CASES))]
        values = [float(results[(mode, e, d)][column]) for e, d, _ in CASES]
        bars = ax.bar(xs, values, width, color=color, label=label)
        for bar, value in zip(bars, values):
            ax.annotate(fmt(value), (bar.get_x() + bar.get_width() / 2, bar.get_height()),
                        xytext=(0, 3), textcoords="offset points", ha="center", va="bottom",
                        fontsize=8, color=TEXT)
    ax.set_xticks(range(len(CASES)), [c[2] for c in CASES], color=TEXT)
    style(ax, ylabel)
    ax.set_title(title, loc="left", color=TEXT, fontsize=12)
    ax.legend(frameon=False, loc="upper right", fontsize=9, labelcolor=TEXT)
    fig.tight_layout()
    fig.savefig(os.path.join(HERE, filename))
    plt.close(fig)


def memory(results):
    fig, ax = plt.subplots(figsize=(10, 2.6))
    labels, values, colors = [], [], []
    for mode, label, color in MODES:
        labels.append(label)
        values.append(max(float(r["fpm_rss_mb"]) for k, r in results.items() if k[0] == mode))
        colors.append(color)
    bars = ax.barh(labels[::-1], values[::-1], 0.5, color=colors[::-1])
    for bar, value in zip(bars, values[::-1]):
        ax.annotate(f"{value:.0f} MB", (bar.get_width(), bar.get_y() + bar.get_height() / 2),
                    xytext=(4, 0), textcoords="offset points", va="center", fontsize=9, color=TEXT)
    ax.grid(axis="x", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right", "bottom"):
        ax.spines[side].set_visible(False)
    ax.tick_params(colors=TEXT, length=0)
    ax.set_xlabel("resident memory of all FPM processes, MB (highest of the runs)", color=TEXT_SECONDARY)
    ax.set_title("Memory", loc="left", color=TEXT, fontsize=12)
    fig.tight_layout()
    fig.savefig(os.path.join(HERE, "memory.svg"))
    plt.close(fig)


results = load()
grouped(results, "rps", "requests per second", "Throughput (higher is better)", "rps.svg",
        lambda v: f"{v:,.0f}")
grouped(results, "p99_ms", "99th percentile latency, ms", "Latency, p99 (lower is better)", "p99.svg",
        lambda v: f"{v:.0f}" if v >= 10 else f"{v:.1f}")
memory(results)
