"""Draws the charts of the worker mode benchmark from results.csv.

python3 charts.py  (next to results-new.csv and results-reuse.csv; writes
rps-new.svg, p99-new.svg, rps-reuse.svg, p99-reuse.svg and memory.svg from the reuse series)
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


def load(name):
    with open(os.path.join(HERE, name)) as f:
        return {(r["mode"], r["endpoint"], r["db"]): r for r in csv.DictReader(f)}


def style(ax, ylabel):
    ax.set_ylabel(ylabel, color=TEXT_SECONDARY)
    ax.grid(axis="y", color=GRID, linewidth=0.8)
    ax.set_axisbelow(True)
    for side in ("top", "right", "left"):
        ax.spines[side].set_visible(False)
    ax.spines["bottom"].set_color(GRID)
    ax.tick_params(colors=TEXT_SECONDARY, length=0)


def grouped(results, cases, column, ylabel, title, filename, fmt):
    """One panel per case, each on its own scale: the cases differ by an order of
    magnitude, and one scale would flatten all but the largest."""
    fig, axes = plt.subplots(1, len(cases), figsize=(2.3 * len(cases) + 0.6, 3.8))
    for ax, (endpoint, db, name) in zip(axes, cases):
        values = [float(results[(mode, endpoint, db)][column]) for mode, _, _ in MODES]
        bars = ax.bar(range(len(MODES)), values, 0.72, color=[color for _, _, color in MODES])
        for bar, value in zip(bars, values):
            ax.annotate(fmt(value), (bar.get_x() + bar.get_width() / 2, bar.get_height()),
                        xytext=(0, 3), textcoords="offset points", ha="center", va="bottom",
                        fontsize=8, color=TEXT)
        ax.set_xticks([])
        ax.set_xlabel(name, color=TEXT, fontsize=9)
        ax.margins(y=0.15)
        style(ax, "")
    axes[0].set_ylabel(ylabel, color=TEXT_SECONDARY)
    fig.suptitle(title, x=0.01, ha="left", color=TEXT, fontsize=12)
    fig.legend(handles=axes[0].patches, labels=[label for _, label, _ in MODES], frameon=False,
               loc="lower center", ncol=len(MODES), fontsize=9, labelcolor=TEXT)
    fig.tight_layout(rect=(0, 0.08, 1, 0.95))
    fig.savefig(os.path.join(HERE, filename))
    plt.close(fig)


def memory(results, filename):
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
    fig.savefig(os.path.join(HERE, filename))
    plt.close(fig)


for conn, cases, subtitle in (
    ("new", CASES, "a database connection opened per request"),
    ("reuse", CASES[1:], "connections reused: persistent in classic FPM, a PDO pool per worker child"),
):
    results = load(f"results-{conn}.csv")
    grouped(results, cases, "rps", "requests per second", f"Throughput, {subtitle} (higher is better)",
            f"rps-{conn}.svg", lambda v: f"{v:,.0f}")
    grouped(results, cases, "p99_ms", "99th percentile latency, ms",
            f"Latency p99, {subtitle} (lower is better)", f"p99-{conn}.svg",
            lambda v: f"{v:.0f}" if v >= 10 else f"{v:.1f}")
    if conn == "reuse":
        memory(results, "memory.svg")
