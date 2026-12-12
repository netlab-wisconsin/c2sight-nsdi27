#!/usr/bin/env python3
"""scripts/plot_rsf_controls.py — did the Remote SF cause the eviction ramp, or
did socket 0's own cache?  Reads the --ways-stability arms under
log/rsf_stability/ctrl_* and draws the control comparison.

WHY THRESHOLD-FREE
------------------
The main arm classifies a victim re-read as "evicted" at > 400 ns, which works
because an HDM refetch is ~700-1050 ns against a ~135 ns hit.  The DRAM controls
have no such gap — a host-DRAM refetch is ~150-210 ns, barely above the hit — so
ANY single threshold either misses every DRAM eviction or counts every DRAM hit.
A threshold-based comparison across these arms would be rigged by construction.

So this plots the LATENCY ITSELF: the median (does the typical re-read get
slower?) and the p90 (does even a minority get slower?).  If an arm's victim is
never displaced, both stay pinned at its hit floor no matter how large K gets,
and no threshold has to be argued about.

usage: python3 scripts/plot_rsf_controls.py [--out log/rsf_stability/controls.png]
"""
import argparse
import csv
import glob
import os
import statistics
import sys

# dataviz categorical slots 1-4 (light).  Validated together:
#   worst adjacent CVD dE 9.1 (protan), normal-vision 22.9, all bands PASS.
#   WARN: aqua and yellow sit under 3:1 on a light surface -> the relief rule
#   applies, so every series carries a DIRECT LABEL, not just a legend entry.
SERIES = [
    # dir suffix        legend label                       short (direct label)  color    z  dy
    ("main_hdm_remote", "HDM · remote socket — Remote SF", "HDM · remote",   "#2a78d6", 5, 0),
    ("ctrl_hdm_local",  "HDM · local socket (control)",    "HDM · local",    "#eb6834", 4, 15),
    ("ctrl_dram_remote","DRAM node1 · remote (control)",   "DRAM n1 · remote", "#1baf7a", 3, 0),
    ("ctrl_dram_local", "DRAM node0 · local (LLC control)","DRAM n0 · local", "#eda100", 2, -15),
]

GRID = "#d8d7d2"
INK = "#0b0b0b"
INK2 = "#52514e"


def load(root, suffix):
    """-> {K: [ns, ...]} from an arm's per-rep stability CSV."""
    path = os.path.join(root, f"ctrl_{suffix}", "csv", "rsf_stability.csv")
    if not os.path.isfile(path):
        return None
    by_k = {}
    with open(path) as fh:
        for r in csv.DictReader(fh):
            by_k.setdefault(int(r["K"]), []).append(float(r["ns"]))
    return by_k


def pct(xs, q):
    xs = sorted(xs)
    if not xs:
        return float("nan")
    i = min(len(xs) - 1, max(0, int(round(q * (len(xs) - 1)))))
    return xs[i]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default="log/rsf_stability")
    ap.add_argument("--out", default="log/rsf_stability/controls.png")
    args = ap.parse_args()

    arms = []
    for suffix, label, short, color, z, dy in SERIES:
        by_k = load(args.root, suffix)
        if by_k is None:
            print(f"[skip] no data for {suffix}", file=sys.stderr)
            continue
        arms.append((suffix, label, short, color, z, dy, by_k))
    if not arms:
        print("no arms found", file=sys.stderr)
        return 1

    # ---- text table (the numbers behind the figure) ----
    print(f"{'arm':<18}{'K':>9}{'MiB':>6}{'n':>5}{'p25':>7}{'med':>7}{'p90':>8}"
          f"{'max':>8}   victim re-read ns")
    print("-" * 88)
    for suffix, label, short, color, z, dy, by_k in arms:
        for K in sorted(by_k):
            v = by_k[K]
            print(f"{suffix:<18}{K:>9}{K * 64 / 2**20:>6.0f}{len(v):>5}"
                  f"{pct(v, .25):>7.0f}{pct(v, .50):>7.0f}{pct(v, .90):>8.0f}"
                  f"{max(v):>8.0f}")
        print()

    # ---- verdict, stated from the numbers rather than the picture ----
    print("verdict per arm (does the victim re-read slow down as K grows?)")
    base_hi = None
    for suffix, label, short, color, z, dy, by_k in arms:
        Ks = sorted(by_k)
        lo_med, hi_med = pct(by_k[Ks[0]], .5), pct(by_k[Ks[-1]], .5)
        lo_p90, hi_p90 = pct(by_k[Ks[0]], .9), pct(by_k[Ks[-1]], .9)
        moved = (hi_med - lo_med > 100) or (hi_p90 - lo_p90 > 200)
        print(f"  {suffix:<18} med {lo_med:>5.0f} -> {hi_med:>6.0f} ns   "
              f"p90 {lo_p90:>5.0f} -> {hi_p90:>6.0f} ns   "
              f"{'RAMPS' if moved else 'flat'}")
        if suffix == "main_hdm_remote":
            base_hi = hi_med
    if base_hi:
        print("\n  Only an arm whose victim is tracked by the home agent's Remote SF"
              "\n  should ramp. A control that ramps too would mean the effect is"
              "\n  socket 0's own cache, not the RSF.")

    # ---- figure ----
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception as e:                                    # noqa: BLE001
        print(f"[plot skipped: {e}]", file=sys.stderr)
        return 0

    fig, axes = plt.subplots(1, 2, figsize=(11.2, 4.6), sharex=True, sharey=True)
    for ax, (q, title) in zip(axes, [(.50, "median re-read latency"),
                                     (.90, "p90 re-read latency")]):
        # the two rails this experiment lives between, named once so the figure
        # explains itself without the caption
        for y, txt in ((139, "cache hit  ~139 ns"), (1048, "CXL.mem refetch  ~1050 ns")):
            ax.axhline(y, color=GRID, lw=1.0, ls=(0, (4, 3)), zorder=1)
            ax.annotate(txt, (0.015, y), xycoords=("axes fraction", "data"),
                        fontsize=7, color=INK2, va="bottom", zorder=2)
        for suffix, label, short, color, z, dy, by_k in arms:
            Ks = sorted(by_k)
            xs = [K * 64 / 2**20 for K in Ks]
            ys = [pct(by_k[K], q) for K in Ks]
            if q == .50:                       # IQR band only on the median panel
                lo = [pct(by_k[K], .25) for K in Ks]
                hi = [pct(by_k[K], .75) for K in Ks]
                ax.fill_between(xs, lo, hi, color=color, alpha=.12, lw=0, zorder=z)
            ax.plot(xs, ys, color=color, lw=2.0, marker="o", ms=6,
                    mec="#fcfcfb", mew=1.4, zorder=z + 10, label=label)
            # relief rule: aqua and yellow fall under 3:1 on this surface, so
            # identity never rests on the swatch alone. dy staggers the three
            # controls, which otherwise land on the same pixel.
            ax.annotate(short, (xs[-1], ys[-1]), textcoords="offset points",
                        xytext=(9, dy), fontsize=7.5, color=color, va="center",
                        zorder=30, fontweight="medium")
        ax.set_xscale("log")
        ax.set_title(title, fontsize=10, color=INK, loc="left")
        ax.set_xlabel("interfering lines touched (MiB)", fontsize=9, color=INK2)
        ax.grid(True, axis="y", color=GRID, lw=.6, zorder=0)
        ax.set_axisbelow(True)
        for sp in ("top", "right"):
            ax.spines[sp].set_visible(False)
        for sp in ("left", "bottom"):
            ax.spines[sp].set_color(GRID)
        ax.tick_params(colors=INK2, labelsize=8.5)
        ax.set_xlim(3.0, 190)
        ax.set_ylim(0, 1220)
    axes[0].set_ylabel("victim re-read latency (ns)", fontsize=9, color=INK2)
    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, fontsize=8, frameon=False, ncol=4,
               loc="lower center", bbox_to_anchor=(.5, -.005), labelcolor=INK2,
               columnspacing=2.4, handlelength=1.8)
    fig.suptitle("Only the remote socket caching DEVICE memory loses the victim\n"
                 "— the ramp needs both conditions, so it is the Remote SF, "
                 "not socket 0's own cache",
                 fontsize=10.5, color=INK, x=.012, ha="left", y=.985)
    fig.tight_layout(rect=(0, .07, 1, .90))
    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    fig.savefig(args.out, dpi=160, facecolor="#fcfcfb")
    print(f"\nplot -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
