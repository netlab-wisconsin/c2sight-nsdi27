#!/usr/bin/env python3
"""Analyze a --hitme-size run: hit/dir vs N per (family, arm), §4.7 verdicts.

Reads csv/hitme_size_sweep.csv (+ csv/hitme_size_trials.csv for the CLOCKTICKS
contamination check, and the C-written verdict.json for the dmesg witness).
Writes plots/hitme_size_<family>.png, summary.md and verdict.json back into the
run directory.

Spec: doc/specs/done/2026-08-16-hitme-size-ways-ds.zh.md §4.6/§4.7. Verdicts:
  crossing          alloc_fwd hit drops >= 0.30 and dir rises >= 0.30 from N=0,
                    noalloc_dram does NOT move the same way
  flat              max N reached, alloc hit drop < 0.15 and dir rise < 0.15
  generic_pressure  alloc_fwd AND noalloc_dram both move
  partial           alloc moved but below the crossing thresholds
  contaminated      N=0 gate failed, |clktk| med > 5000/op in any trial,
                    or external 0x2ff0 writers during the run (dmesg)

Usage: python3 python/re/analyze_hitme_size.py <run-dir> [--families a,b] [--no-plots]
"""

import argparse
import json
import os
import sys

import pandas as pd

# Fixed categorical slots (dataviz reference palette, validated): the color
# follows the ARM, never the arm's rank — a filter that drops an arm must not
# repaint the survivors.
ARM_COLORS = {
    "alloc_fwd": "#2a78d6",       # slot 1 blue    — the pressure arm
    "noalloc_dram": "#eb6834",    # slot 2 orange  — the traffic control
    "home_touch_kill": "#1baf7a", # slot 3 aqua    — the kill mechanism check
}
ARM_MARKERS = {"alloc_fwd": "o", "noalloc_dram": "s", "home_touch_kill": "^"}

HIT_DROP, DIR_RISE = 0.30, 0.30   # crossing thresholds (§4.7)
NA_MOVE = 0.15                    # noalloc "moves similarly" bound
FLAT_BOUND = 0.15
GATE_HIT, GATE_DIR = 0.85, 0.20   # N=0 gate (§10)
CLKTK_LIMIT = 5000.0              # |clktk med|/op beyond this = bogus window


def load_sweep(run_dir: str) -> pd.DataFrame:
    path = os.path.join(run_dir, "csv", "hitme_size_sweep.csv")
    if not os.path.exists(path):
        sys.exit(f"missing {path} — run --hitme-size first")
    df = pd.read_csv(path)
    for col in ("N",):
        df[col] = df[col].astype("int64")
    return df


def clktk_contaminated(run_dir: str, family: str) -> bool:
    path = os.path.join(run_dir, "csv", "hitme_size_trials.csv")
    if not os.path.exists(path):
        return False
    tr = pd.read_csv(path)
    tr = tr[tr["family"] == family]
    if tr.empty or "clktk_per_op" not in tr.columns:
        return False
    return bool((tr["clktk_per_op"].abs() > CLKTK_LIMIT).any())


def dmesg_contaminated(run_dir: str) -> bool:
    path = os.path.join(run_dir, "verdict.json")
    if not os.path.exists(path):
        return False
    try:
        with open(path) as f:
            v = json.load(f)
    except (json.JSONDecodeError, OSError):
        return False
    a, b = v.get("dmesg_foreign_before"), v.get("dmesg_foreign_after")
    return isinstance(a, int) and isinstance(b, int) and b > a


def series(df: pd.DataFrame, arm: str) -> pd.DataFrame:
    return df[df["arm"] == arm].sort_values("N").reset_index(drop=True)


def family_verdict(df: pd.DataFrame, run_dir: str) -> dict:
    """§4.7 verdict for one family's rows."""
    fam = str(df["family"].iloc[0])
    out = {
        "family": fam, "verdict": "flat", "crossing_n": 0,
        "alloc_drop": 0.0, "alloc_rise": 0.0,
        "noalloc_drop": 0.0, "noalloc_rise": 0.0,
        "n0_hit": None, "n0_dir": None, "gate_ok": True,
        "contaminated": False,
    }
    alloc = series(df, "alloc_fwd")
    noal = series(df, "noalloc_dram")
    if alloc.empty or noal.empty:
        out["verdict"] = "contaminated"   # missing the required arm pair
        out["contaminated"] = True
        return out
    n0 = alloc[alloc["N"] == 0]
    if n0.empty:
        out["verdict"] = "contaminated"   # no gate row
        out["contaminated"] = True
        return out
    out["n0_hit"] = float(n0["victim_hit_med_per_op"].iloc[0])
    out["n0_dir"] = float(n0["victim_dir_med_per_op"].iloc[0])
    gate = (out["n0_hit"] >= GATE_HIT and out["n0_dir"] <= GATE_DIR)
    out["gate_ok"] = bool(gate)
    if not gate or clktk_contaminated(run_dir, fam) or dmesg_contaminated(run_dir):
        out["verdict"] = "contaminated"
        out["contaminated"] = True
        return out

    a = alloc[alloc["N"] > 0]
    b = noal[noal["N"] > 0]
    out["alloc_drop"] = float((out["n0_hit"] - a["victim_hit_med_per_op"]).max())
    out["alloc_rise"] = float((a["victim_dir_med_per_op"] - out["n0_dir"]).max())
    out["noalloc_drop"] = float((out["n0_hit"] - b["victim_hit_med_per_op"]).max())
    out["noalloc_rise"] = float((b["victim_dir_med_per_op"] - out["n0_dir"]).max())

    cross = a[(out["n0_hit"] - a["victim_hit_med_per_op"] >= HIT_DROP)
              & (a["victim_dir_med_per_op"] - out["n0_dir"] >= DIR_RISE)]
    if not cross.empty:
        out["crossing_n"] = int(cross["N"].iloc[0])
    if out["crossing_n"] and (out["noalloc_drop"] >= NA_MOVE
                              and out["noalloc_rise"] >= NA_MOVE):
        out["verdict"] = "generic_pressure"
    elif out["crossing_n"]:
        out["verdict"] = "crossing"
    elif out["alloc_drop"] < FLAT_BOUND and out["alloc_rise"] < FLAT_BOUND:
        out["verdict"] = "flat"
    elif out["noalloc_drop"] >= NA_MOVE and out["noalloc_rise"] >= NA_MOVE:
        out["verdict"] = "generic_pressure"
    else:
        out["verdict"] = "partial"
    return out


def plot_family(df: pd.DataFrame, run_dir: str, verdict: dict) -> str:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    fam = verdict["family"]
    fig, axes = plt.subplots(3, 1, figsize=(7.2, 8.4), sharex=True)
    metrics = [("victim_hit_med_per_op", "victim hit /op"),
               ("victim_dir_med_per_op", "victim dir /op"),
               ("victim_lat_med_ns", "lat med (ns)")]
    for ax, (col, ylab) in zip(axes, metrics):
        for arm in ("alloc_fwd", "noalloc_dram", "home_touch_kill"):
            s = series(df, arm)
            if s.empty:
                continue
            ax.plot(s["N"], s[col], color=ARM_COLORS[arm],
                    marker=ARM_MARKERS[arm], markersize=6, linewidth=1.6,
                    label=arm)
        ax.set_ylabel(ylab, fontsize=9)
        ax.set_xscale("log")
        ax.grid(True, which="both", axis="x", color="#d8d7d3", linewidth=0.6)
        ax.grid(True, which="major", axis="y", color="#d8d7d3", linewidth=0.6)
        ax.tick_params(labelsize=8)
        for s in ("top", "right"):
            ax.spines[s].set_visible(False)
    # gate reference lines on the hit/dir panels (no dual axis — same units)
    axes[0].axhline(GATE_HIT, color="#8a8884", linewidth=0.8, linestyle=":")
    axes[1].axhline(GATE_DIR, color="#8a8884", linewidth=0.8, linestyle=":")
    axes[1].axhline(0.80, color="#8a8884", linewidth=0.8, linestyle=":")
    if verdict["crossing_n"]:
        for ax in axes:
            ax.axvline(verdict["crossing_n"], color="#b3261e", linewidth=0.9,
                       linestyle="--")
        axes[0].text(verdict["crossing_n"], axes[0].get_ylim()[1],
                     f" crossing N={verdict['crossing_n']}", fontsize=8,
                     color="#b3261e", va="top")
    axes[0].legend(fontsize=8, frameon=False, ncol=3)
    axes[2].set_xlabel("candidate entries N", fontsize=9)
    fig.suptitle(f"{fam} — verdict {verdict['verdict']}", fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.97))
    outdir = os.path.join(run_dir, "plots")
    os.makedirs(outdir, exist_ok=True)
    path = os.path.join(outdir, f"hitme_size_{fam}.png")
    fig.savefig(path, dpi=150)
    plt.close(fig)
    return path


def write_outputs(run_dir: str, verdicts: list[dict]) -> None:
    lines = ["# HitMe size sweep — analyzer summary", "",
             "Verdicts per spec §4.7, computed from "
             "`csv/hitme_size_sweep.csv` (per-trial medians).", "",
             "| family | verdict | crossing_n | alloc drop/rise | "
             "noalloc drop/rise | N0 hit/dir | gate | contaminated |",
             "|---|---|---|---|---|---|---|---|"]
    for v in verdicts:
        lines.append(
            f"| {v['family']} | {v['verdict']} | {v['crossing_n']} | "
            f"{v['alloc_drop']:.2f}/{v['alloc_rise']:.2f} | "
            f"{v['noalloc_drop']:.2f}/{v['noalloc_rise']:.2f} | "
            f"{v['n0_hit'] if v['n0_hit'] is not None else 'nan'}/"
            f"{v['n0_dir'] if v['n0_dir'] is not None else 'nan'} | "
            f"{'ok' if v['gate_ok'] else 'FAIL'} | "
            f"{'yes' if v['contaminated'] else 'no'} |")
    with open(os.path.join(run_dir, "summary.md"), "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(os.path.join(run_dir, "verdict.json"), "w") as f:
        json.dump({"families": verdicts}, f, indent=2)
        f.write("\n")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--families", default=None,
                    help="comma list of families to analyze (default: all)")
    ap.add_argument("--no-plots", action="store_true")
    args = ap.parse_args()
    df = load_sweep(args.run_dir)
    if args.families:
        keep = set(args.families.split(","))
        df = df[df["family"].isin(keep)]
    verdicts, plots = [], []
    for fam, fdf in df.groupby("family"):
        v = family_verdict(fdf, args.run_dir)
        verdicts.append(v)
        if not args.no_plots:
            try:
                plots.append(plot_family(fdf, args.run_dir, v))
            except Exception as e:  # plots are best-effort; the verdict stands
                print(f"[plot] {fam}: {e}", file=sys.stderr)
    write_outputs(args.run_dir, verdicts)
    for v in verdicts:
        print(f"{v['family']:<16} {v['verdict']:<16} crossing_n={v['crossing_n']}"
              f"  alloc {v['alloc_drop']:.2f}/{v['alloc_rise']:.2f}"
              f"  noalloc {v['noalloc_drop']:.2f}/{v['noalloc_rise']:.2f}"
              f"  gate={'ok' if v['gate_ok'] else 'FAIL'}")
    print(f"wrote summary.md, verdict.json, {len(plots)} plot(s) "
          f"-> {args.run_dir}")


if __name__ == "__main__":
    main()
