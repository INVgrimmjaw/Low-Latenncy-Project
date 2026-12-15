#!/usr/bin/env python3
"""Backtests a strategy over many recordings and parameter sets, in parallel.

Each recording (normally one hour) is backtested on its own, for every
combination of the --grid values. The hours are split in time order into a
training set (to pick parameters) and a test set (to check them on data they
were not tuned on). For each parameter set it reports PnL before and after
fees and the per-fill markouts: the spread earned at the fill and how the mid
moved 1 s, 5 s and 30 s later (negative drift = adverse selection).

usage:
  python3 tools/research.py [--files GLOB ...] [--grid section.key=v1,v2 ...]
                            [--set section.key=value ...] [--train 0.7]
                            [--workers 4] [--name NAME] [--config config/backtest.toml]
example:
  python3 tools/research.py --grid engine.requote_ticks=1,2,3 --grid strategy.min_half_spread_ticks=1,2,4
Settings the config reads as decimal strings need their quotes, e.g. --grid 'strategy.quote_qty="0.0001","0.0002"'

Writes out/research/NAME/summary.csv (one row per parameter set) and
hours.csv (one row per parameter set and hour). Files modified in the last two
minutes are skipped: the recorder may still be writing them.
"""
import argparse
import concurrent.futures as cf
import csv
import glob
import itertools
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BIN = Path(os.environ.get("TRADE_BIN", Path.home() / "build/trade/release/trade"))
HORIZONS = ("1s", "5s", "30s")
RESULT_RE = re.compile(
    r"result: position (\S+) \| realized (\S+) \| unrealized (\S+) \| fees (\S+) \| total PnL (\S+) \| "
    r"fills (\d+), volume (\S+), orders (\d+) \(\+(\d+) replaces, (\d+) cancels\), rejects (\d+), risk blocks (\d+)")


def edit_toml(text, overrides):
    """Sets section.key = value in a TOML text, adding keys or sections that are missing."""
    lines = text.splitlines()
    for dotted, value in overrides.items():
        section, key = dotted.rsplit(".", 1)
        cur, done, insert_at = None, False, None
        for i, line in enumerate(lines):
            s = line.strip()
            if s.startswith("["):  # a table header: key lines never start with "["
                if cur == section and insert_at is None:
                    insert_at = i
                cur = s[1:s.index("]")].strip()
                continue
            if cur == section and re.match(rf"{re.escape(key)}\s*=", s):
                comment = line[line.index("#"):] if "#" in line and not line.strip().startswith("#") else ""
                lines[i] = f"{key} = {value}" + (f"  {comment}" if comment else "")
                done = True
                break
        if done:
            continue
        if cur == section and insert_at is None:
            insert_at = len(lines)
        if insert_at is not None:
            lines.insert(insert_at, f"{key} = {value}")
        else:
            lines += ["", f"[{section}]", f"{key} = {value}"]
    return "\n".join(lines) + "\n"


def run_one(job):
    """Backtests one file with one parameter set. Returns the hour's metrics."""
    pid, params, data, base_cfg, workdir, keep = job
    d = Path(workdir) / pid / Path(data).stem
    d.mkdir(parents=True, exist_ok=True)
    cfg_text = edit_toml(base_cfg, {**params, "paths.log_dir": f'"{d / "logs"}"'})
    (d / "config.toml").write_text(cfg_text)
    out = d / "out"
    p = subprocess.run([str(BIN), "--mode", "backtest", "--config", str(d / "config.toml"), "--data", data,
                        "--out", str(out)], capture_output=True, text=True, cwd=ROOT)
    m = RESULT_RE.search(p.stdout + p.stderr)
    if p.returncode != 0 or not m:
        tail = (p.stdout + p.stderr)[-600:]
        raise RuntimeError(f"backtest failed for {data} with {params}: rc={p.returncode}\n{tail}")
    pos, realized, unreal, fees, net = (float(m.group(i)) for i in range(1, 6))
    r = {"fills": int(m.group(6)), "volume": float(m.group(7)), "orders": int(m.group(8)),
         "replaces": int(m.group(9)), "rejects": int(m.group(11)), "risk_blocks": int(m.group(12)),
         "net": net, "fees": fees, "gross": net + fees, "position": pos}
    # markout sums (quantity weighted, in bps of the fill price)
    w = spread = fee_bps = 0.0
    drift = {h: [0.0, 0.0] for h in HORIZONS}
    with open(out / "fills.csv") as f:
        for row in csv.DictReader(f):
            px, qty, mid = float(row["price"]), float(row["qty"]), float(row["mid"])
            if px <= 0 or mid <= 0:
                continue
            s = 1.0 if row["side"] == "BUY" else -1.0
            w += qty
            spread += qty * s * (mid - px) / px * 1e4
            fee_bps += float(row["fee"]) / (px * qty) * 1e4 * qty
            for h in HORIZONS:
                mh = float(row[f"mid_{h}"])
                if mh > 0:
                    drift[h][0] += qty * s * (mh - mid) / px * 1e4
                    drift[h][1] += qty
    r["w"], r["spread_sum"], r["fee_sum"] = w, spread, fee_bps
    for h in HORIZONS:
        r[f"drift_{h}_sum"], r[f"drift_{h}_w"] = drift[h]
    if not keep:
        shutil.rmtree(d, ignore_errors=True)
    return r


def aggregate(hours):
    """Combines per-hour results into totals and quantity-weighted markouts."""
    a = {"hours": len(hours)}
    if not hours:
        return a
    for k in ("net", "gross", "fees", "fills", "volume", "orders", "replaces", "rejects", "risk_blocks"):
        a[k] = sum(h[k] for h in hours)
    nets = [h["net"] for h in hours]
    a["net_per_hour"] = sum(nets) / len(nets)
    a["net_hour_sd"] = math.sqrt(sum((x - a["net_per_hour"]) ** 2 for x in nets) / max(1, len(nets) - 1))
    a["gross_pos_hours"] = sum(1 for h in hours if h["gross"] > 0) / len(hours)
    w = sum(h["w"] for h in hours)
    a["spread_bps"] = sum(h["spread_sum"] for h in hours) / w if w else 0.0
    a["fee_bps"] = sum(h["fee_sum"] for h in hours) / w if w else 0.0
    for h in HORIZONS:
        wh = sum(x[f"drift_{h}_w"] for x in hours)
        a[f"drift_{h}_bps"] = sum(x[f"drift_{h}_sum"] for x in hours) / wh if wh else 0.0
    return a


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--files", nargs="*", default=["data/BTCUSDT_*.bin"], help="recordings (globs)")
    ap.add_argument("--grid", action="append", default=[], help="section.key=v1,v2,... (repeatable)")
    ap.add_argument("--set", action="append", default=[], help="section.key=value for every run (repeatable)")
    ap.add_argument("--config", default="config/backtest.toml")
    ap.add_argument("--train", type=float, default=0.7, help="share of hours (oldest first) used for training")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--name", default=time.strftime("%Y%m%d_%H%M%S"))
    ap.add_argument("--keep", action="store_true", help="keep each run's fills/pnl/logs in the work dir")
    a = ap.parse_args()

    now = time.time()
    files = sorted({str((ROOT / f).resolve()) if not os.path.isabs(f) else f
                    for g in a.files for f in glob.glob(str(ROOT / g) if not os.path.isabs(g) else g)})
    files = [f for f in files if now - os.path.getmtime(f) > 120]
    if not files:
        sys.exit("no finished recordings matched " + " ".join(a.files))
    n_train = len(files) if len(files) == 1 else min(len(files) - 1, max(1, round(len(files) * a.train)))
    split = {f: ("train" if i < n_train else "test") for i, f in enumerate(files)}

    fixed = dict(s.split("=", 1) for s in a.set)
    grid_keys = [g.split("=", 1)[0] for g in a.grid]
    grid_vals = [g.split("=", 1)[1].split(",") for g in a.grid]
    combos = [dict(zip(grid_keys, vals)) for vals in itertools.product(*grid_vals)] if a.grid else [{}]
    base_cfg = (ROOT / a.config).read_text()

    out_dir = ROOT / "out" / "research" / a.name
    out_dir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.gettempdir()) / "trade_research" / a.name
    jobs = []
    for ci, combo in enumerate(combos):
        params = {**fixed, **combo}
        for f in files:
            jobs.append((f"p{ci:03d}", params, f, base_cfg, str(work), a.keep))
    print(f"{len(files)} recordings ({n_train} train, {len(files) - n_train} test) x {len(combos)} parameter sets "
          f"= {len(jobs)} backtests on {a.workers} workers")

    results = {}
    t0 = time.time()
    with cf.ThreadPoolExecutor(max_workers=a.workers) as ex:
        futs = {ex.submit(run_one, j): j for j in jobs}
        for k, fu in enumerate(cf.as_completed(futs), 1):
            j = futs[fu]
            results[(j[0], j[2])] = fu.result()
            if k % max(1, len(jobs) // 10) == 0 or k == len(jobs):
                print(f"  {k}/{len(jobs)} done ({time.time() - t0:.0f}s)", flush=True)

    hour_rows, summary = [], []
    for ci, combo in enumerate(combos):
        pid = f"p{ci:03d}"
        params = {**fixed, **combo}
        per = {"train": [], "test": []}
        for f in files:
            r = results[(pid, f)]
            per[split[f]].append(r)
            hour_rows.append({"set": pid, **params, "file": Path(f).name, "split": split[f],
                              **{k: r[k] for k in ("net", "gross", "fees", "fills", "position", "rejects")},
                              "spread_bps": r["spread_sum"] / r["w"] if r["w"] else 0.0,
                              **{f"drift_{h}_bps": (r[f"drift_{h}_sum"] / r[f"drift_{h}_w"]
                                                    if r[f"drift_{h}_w"] else 0.0) for h in HORIZONS}})
        row = {"set": pid, **params}
        for part in ("train", "test"):
            for k, v in aggregate(per[part]).items():
                row[f"{part}_{k}"] = v
        summary.append(row)

    def write(path, rows):
        keys = list(dict.fromkeys(k for r in rows for k in r))
        with open(path, "w", newline="") as f:
            wr = csv.DictWriter(f, fieldnames=keys)
            wr.writeheader()
            wr.writerows(rows)

    write(out_dir / "hours.csv", hour_rows)
    write(out_dir / "summary.csv", summary)

    # console table, best training gross PnL first
    summary.sort(key=lambda r: r.get("train_gross", 0), reverse=True)
    label = lambda r: " ".join(f"{k.split('.')[-1]}={r[k]}" for k in grid_keys) or "base"
    print(f"\n{'parameters':<42} {'part':<5} {'hrs':>3} {'fills':>6} {'gross':>8} {'net':>8} "
          f"{'spread':>7} {'d1s':>6} {'d5s':>6} {'d30s':>6}  (USDT; bps per fill)")
    for r in summary:
        for part in ("train", "test"):
            if r.get(f"{part}_hours", 0) == 0:
                continue
            print(f"{label(r):<42} {part:<5} {r[f'{part}_hours']:>3} {r[f'{part}_fills']:>6} "
                  f"{r[f'{part}_gross']:>8.3f} {r[f'{part}_net']:>8.3f} {r[f'{part}_spread_bps']:>7.2f} "
                  f"{r[f'{part}_drift_1s_bps']:>6.2f} {r[f'{part}_drift_5s_bps']:>6.2f} {r[f'{part}_drift_30s_bps']:>6.2f}")
    print(f"\nwrote {out_dir}/summary.csv and hours.csv")


if __name__ == "__main__":
    main()
