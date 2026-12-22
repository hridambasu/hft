#!/usr/bin/env python3
"""Draws the README charts from hft_backtest CSV output.

  hft_backtest --seed 101 --csv equity.csv
  hft_backtest --sweep-latency --strategy latency_arb --seed 201 --seeds 10 --csv sweep.csv
  scripts/plot.py --equity equity.csv --sweep sweep.csv --out docs/img
"""

import argparse
import csv
from collections import defaultdict
from pathlib import Path

import matplotlib

matplotlib.use("svg")
import matplotlib.pyplot as plt  # noqa: E402

BLUE, INK, MUTED, GRID = "#257de0", "#191919", "#666666", "#e6e6e6"
TITLES = {
    "market_maker": "Market maker",
    "order_flow": "Order flow",
    "pairs": "Pairs",
    "latency_arb": "Latency arbitrage",
}

plt.rcParams.update({
    "svg.hashsalt": "hft",  # reproducible output
    "font.family": "sans-serif",
    "font.size": 10,
    "text.color": INK,
    "axes.labelcolor": MUTED,
    "axes.edgecolor": GRID,
    "xtick.color": MUTED,
    "ytick.color": MUTED,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.grid": True,
    "axes.grid.axis": "y",
    "grid.color": GRID,
    "axes.axisbelow": True,
})


def dollars(x, _=None):
    return f"-${-x:,.0f}" if x < 0 else f"${x:,.0f}"


def save(fig, path):
    fig.savefig(path, facecolor="white", metadata={"Date": None})
    plt.close(fig)
    print("wrote", path)


def equity(source, out):
    curves = defaultdict(lambda: ([], []))
    with open(source, newline="") as f:
        for row in csv.DictReader(f):
            if row["strategy"] in TITLES:
                xs, ys = curves[row["strategy"]]
                xs.append(float(row["seconds"]) / 60)
                ys.append(float(row["pnl"]))
    names = [n for n in TITLES if n in curves]
    fig, axes = plt.subplots(2, 2, figsize=(9, 5.2), layout="constrained")
    for ax, name in zip(axes.flat, names):
        xs, ys = curves[name]
        ax.axhline(0, color=MUTED, lw=0.8)
        ax.plot(xs, ys, color=BLUE, lw=1.6)
        ax.set_title(TITLES[name], loc="left", fontsize=11, fontweight="bold")
        ax.yaxis.set_major_formatter(dollars)
        ax.set_xlim(0, max(xs))
        ax.margins(y=0.12)
    for ax in axes[1]:
        ax.set_xlabel("simulated minutes")
    fig.suptitle("P&L after fees, one simulated hour (each panel has its own scale)", x=0.01,
                 ha="left", fontsize=11, color=MUTED)
    save(fig, out / "equity.svg")


def sweep(source, out):
    with open(source, newline="") as f:
        rows = [r for r in csv.DictReader(f) if r["strategy"] == "latency_arb"]
    x = [float(r["latency_us"]) for r in rows]
    y = [float(r["mean_pnl"]) for r in rows]
    err = [2 * float(r["stderr"]) for r in rows]
    fig, ax = plt.subplots(figsize=(9, 3.8), layout="constrained")
    ax.axhline(0, color=MUTED, lw=0.8)
    ax.errorbar(x, y, yerr=err, color=BLUE, lw=2, marker="o", ms=7, capsize=3, elinewidth=1)
    ax.set_xscale("log")
    ax.set_xticks(x, [f"{v:g}" for v in x])
    ax.minorticks_off()
    ax.yaxis.set_major_formatter(dollars)
    ax.margins(y=0.15)
    ax.set_xlabel("one-way latency, microseconds (log scale)")
    ax.set_title("Latency arbitrage: mean P&L per simulated hour (bars: ±2 standard errors)",
                 loc="left", fontsize=11, fontweight="bold")
    for i in (0, len(x) - 1):
        ax.annotate(dollars(y[i]), (x[i], y[i]), xytext=(0, 14), textcoords="offset points",
                    ha="center")
    save(fig, out / "latency.svg")


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--equity")
    p.add_argument("--sweep")
    p.add_argument("--out", type=Path, default=Path("docs/img"))
    a = p.parse_args()
    if not a.equity and not a.sweep:
        p.error("nothing to do: pass --equity and/or --sweep")
    a.out.mkdir(parents=True, exist_ok=True)
    if a.equity:
        equity(a.equity, a.out)
    if a.sweep:
        sweep(a.sweep, a.out)


if __name__ == "__main__":
    main()
