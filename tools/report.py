#!/usr/bin/env python3
"""Plots PnL, inventory and mid price from an engine run.

usage: python3 tools/report.py out/backtest    (reads pnl.csv and fills.csv, writes report.png)
"""
import csv
import sys
from pathlib import Path


def read(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "out/backtest")
    pnl = read(out / "pnl.csv")
    fills = read(out / "fills.csv")
    if not pnl:
        print(f"{out}/pnl.csv is empty: nothing to plot")
        return 1

    t0 = int(pnl[0]["ts_ns"])
    mins = [(int(r["ts_ns"]) - t0) / 60e9 for r in pnl]
    total = [float(r["total"]) for r in pnl]
    fees = [float(r["fees"]) for r in pnl]
    gross = [t + f for t, f in zip(total, fees)]
    pos = [float(r["position"]) for r in pnl]
    mid = [float(r["mid"]) for r in pnl]

    buys = sum(1 for f in fills if f["side"] == "BUY")
    print(f"{len(fills)} fills ({buys} buys, {len(fills) - buys} sells) over {mins[-1]:.1f} min")
    print(f"final PnL {total[-1]:.4f} (before fees {gross[-1]:.4f}, fees {fees[-1]:.4f}), final position {pos[-1]:.8f}")

    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fig, ax = plt.subplots(3, 1, figsize=(11, 8), sharex=True)
    ax[0].plot(mins, total, label="PnL after fees", color="#c1121f")
    ax[0].plot(mins, gross, label="PnL before fees", color="#0b4f8a")
    ax[0].axhline(0, color="#888", lw=0.6)
    ax[0].set_ylabel("quote")
    ax[0].legend(loc="upper left")
    ax[1].step(mins, pos, where="post", color="#10131a")
    ax[1].set_ylabel("inventory")
    ax[2].plot(mins, mid, color="#555")
    ax[2].set_ylabel("mid")
    ax[2].set_xlabel("minutes")
    fig.tight_layout()
    fig.savefig(out / "report.png", dpi=110)
    print(f"wrote {out / 'report.png'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
