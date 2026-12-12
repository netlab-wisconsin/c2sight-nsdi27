#!/usr/bin/env python3
"""
plot_path1_bwlat — path1 (cache-hit) bandwidth-latency curves, host read.

WHAT THIS FIGURE IS.  The same axes as the path2 bandwidth-latency set --
achieved bandwidth on x, victim read latency on y, both log2 -- with the
victim's working set moved INSIDE the cache.  path2 asks what a queue costs a
memory access; path1 asks how much of that cost caching removes.

The path2 curves are drawn as wide pale underlays so the two sets can be read
against each other in one frame.  They come from that set's own FROZEN CSVs,
not from log/.

Y IS p50, WITH A p25-p75 I-BAR over the cell's 3 repetitions, on the path1
curves only -- the underlays would be unreadable with error bars on top.

STYLE: doc/writing/plots/PLOT_STYLE.md via paperstyle.py.  Design canvas
(FIG_W_DESIGN x FIG_H_PAIR), the same one the path2 bw-lat figures use.

PALETTE.  Hue is the HOME of the line; the path is line weight + marker.
CVD check (Vienot-1999 + OKLab dE x100, all pairs, 2026-08-19,
doc/writing/plots/path2_bw_lat_curve/check_palette.py):
  normal 16.7 / protan 14.1 / deutan 16.3 / tritan 10.5  -> PASS (floor 8.0)
"""
import csv
import hashlib
import json
import os
import subprocess
import sys
from datetime import datetime, timezone

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter          # noqa: E402

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "doc", "writing", "plots"))
from paperstyle import (apply_design_rc, INK, LEGEND_KW_TIGHT,      # noqa: E402
                        fit_left_margin, frame_axes_design,
                        frame_legend_design, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS)

GIB_TO_GB = 1.073741824
PATH2 = os.path.join(REPO, "doc", "writing", "plots", "path2_bw_lat_curve",
                     "data")

C_INTRA = "#0072B2"     # LS cores -> LS home (host DRAM node 1)
C_INTER = "#E69F00"     # LS cores -> RS home (host DRAM node 0)
C_INTD  = "#009E73"     # LS cores -> HDM (device memory, home on socket 1)

LOG_BASE = 2
# Both panels share one x window so they can be read against each other.  It
# starts where path1 has data; path2's low-band points below it are counted in
# the provenance rather than silently dropped.
XLIM   = (8.0, 300.0)      # panel (a): where path1 has data
# Panel (b) needs its own, wider window.  path2's HDM row lives at 2.1-17.8
# GB/s and 393-3261 ns -- outside panel (a)'s box on both axes -- and it is
# the sharpest contrast in the figure, so clipping it away would hide the
# result rather than tidy the plot.
XLIM_B = (1.8, 300.0)
YLIM_B = (20.0, 4000.0)
LW, LW_BASE = 1.8, 3.6
ELW, CAPSIZE = 0.9, 2.0
ALPHA_BASE = 0.32
TOP_PAD_IN, BOTTOM_PAD_IN, RIGHT = 0.15, 0.64, 0.985


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def read_path1(p):
    """analysis/summary_<row>.csv -> (x GB/s, y ns, lo, hi); drops x<=0."""
    xs, ys, lo, hi = [], [], [], []
    for r in csv.DictReader(open(p)):
        x = float(r["achieved_bw_gb_s_median"])
        if x <= 0.0:
            continue                     # a log axis has no place for zero
        xs.append(x)
        ys.append(float(r["lat_p50_ns_median"]))
        lo.append(float(r["lat_p50_ns_p25"]))
        hi.append(float(r["lat_p50_ns_p75"]))
    return xs, ys, lo, hi


def read_path2(p):
    """The frozen path2 host CSV: binary GiB/s on x, p50 ns on y."""
    xs, ys = [], []
    for r in csv.DictReader(open(p)):
        x = float(r["achieved_bw_gib_s_median"]) * GIB_TO_GB
        if x <= 0.0:
            continue
        xs.append(x)
        ys.append(float(r["lat_p50_ns_median"]))
    z = sorted(zip(xs, ys))
    return [a for a, _ in z], [b for _, b in z]


def fmt(v, _pos):
    return "%d" % round(v)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        print("usage: plot_path1_bwlat.py <analysis-dir>")
        return 2
    andir = sys.argv[1].rstrip("/")
    out_dir = os.path.join(andir, "figs")
    os.makedirs(out_dir, exist_ok=True)

    src = {
        "path1_intraC": os.path.join(andir, "summary_intraC.csv"),
        "path1_interC": os.path.join(andir, "summary_interC.csv"),
        "path1_interD": os.path.join(andir, "summary_interD.csv"),
        "path2_intraC": os.path.join(PATH2, "summary_dram.csv"),
        "path2_interC": os.path.join(PATH2, "summary_dram_s0.csv"),
        "path2_interD": os.path.join(PATH2, "summary_hdm.csv"),
    }
    for k, v in src.items():
        if not os.path.exists(v):
            print("MISSING %s: %s" % (k, v))
            return 1

    p1_intra = read_path1(src["path1_intraC"])
    p1_inter = read_path1(src["path1_interC"])
    p1_intd = read_path1(src["path1_interD"])
    p2_intra = read_path2(src["path2_intraC"])
    p2_inter = read_path2(src["path2_interC"])
    p2_intd = read_path2(src["path2_interD"])
    P1 = ((p1_intra, C_INTRA, "o"), (p1_inter, C_INTER, "s"),
          (p1_intd, C_INTD, "^"))
    P2 = ((p2_intra, C_INTRA), (p2_inter, C_INTER), (p2_intd, C_INTD))

    apply_design_rc()
    fig, axes = plt.subplots(1, 2, figsize=(FIG_W_DESIGN, FIG_H_PAIR))
    fig.subplots_adjust(top=1.0 - TOP_PAD_IN / FIG_H_PAIR,
                        bottom=BOTTOM_PAD_IN / FIG_H_PAIR, right=RIGHT,
                        wspace=0.30)

    # Panel (a) is path1 ALONE.  Drawn together with path2 the whole path1 set
    # collapses onto one flat line at the bottom of the frame -- which is the
    # headline, and is what panel (b) is for, but it hides everything path1
    # says about itself.  Panel (a) is that structure at full resolution.
    for ax in axes:
        ax.set_xscale("log", base=LOG_BASE)
        ax.set_yscale("log", base=LOG_BASE)
        ax.grid(True, which="major", zorder=0)
        ax.set_axisbelow(True)
        ax.set_xlabel("Access BW (GB/s)", fontsize=FS_D_X_AXIS)
        ax.xaxis.set_major_locator(FixedLocator([16, 64, 256]))
        ax.xaxis.set_major_formatter(FuncFormatter(fmt))
        ax.tick_params(labelsize=FS_D_TICK)

    axA, axB = axes

    def draw_path1(ax, zo=5):
        for (xs, ys, lo, hi), c, mk in P1:
            elo = [y - l for y, l in zip(ys, lo)]
            ehi = [h - y for y, h in zip(ys, hi)]
            ax.errorbar(xs, ys, yerr=[elo, ehi], color=c, lw=LW, marker=mk,
                        ms=3.4, elinewidth=ELW, capsize=CAPSIZE,
                        capthick=ELW, zorder=zo)

    # ---- (a) path1 only -----------------------------------------------------
    draw_path1(axA)
    axA.set_ylabel("Read Latency (ns)", fontsize=FS_D_Y_AXIS)
    axA.set_xlim(*XLIM)
    axA.set_ylim(21.0, 34.0)
    axA.yaxis.set_major_locator(FixedLocator([22, 26, 30, 34]))
    axA.yaxis.set_major_formatter(FuncFormatter(fmt))

    # ---- (b) path1 against path2 -------------------------------------------
    for (xs, ys), c in P2:
        axB.plot(xs, ys, color=c, lw=LW_BASE, alpha=ALPHA_BASE,
                 solid_capstyle="round", zorder=2)
    draw_path1(axB)
    axB.set_xlim(*XLIM_B)
    axB.set_ylim(*YLIM_B)
    axB.yaxis.set_major_locator(FixedLocator([24, 96, 384, 1536]))
    axB.yaxis.set_major_formatter(FuncFormatter(fmt))

    for ax in axes:
        frame_axes_design(ax)

    h1 = [
        Line2D([], [], color=C_INTRA, lw=LW, marker="o", ms=3.4,
               label="IntraC"),
        Line2D([], [], color=C_INTER, lw=LW, marker="s", ms=3.4,
               label="InterC"),
        Line2D([], [], color=C_INTD, lw=LW, marker="^", ms=3.4,
               label="InterD"),
    ]
    legA = axA.legend(handles=h1, loc="center left", ncol=1,
                      **LEGEND_KW_TIGHT)
    frame_legend_design(legA)
    legA.set_zorder(10)

    h2 = [
        Line2D([], [], color=INK, lw=LW, marker="o", ms=3.4, label="path1"),
        Line2D([], [], color=INK, lw=LW_BASE, alpha=ALPHA_BASE, label="path2"),
    ]
    legB = axB.legend(handles=h2, loc="center left", ncol=1,
                      **LEGEND_KW_TIGHT)
    frame_legend_design(legB)
    legB.set_zorder(10)

    fit_left_margin(fig, axA)

    base = os.path.join(out_dir, "path1_bw_lat_curve")
    fig.savefig(base + ".pdf")
    fig.savefig(base + ".png", dpi=300)

    prov = {
        "script": os.path.basename(__file__),
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "git_sha": subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                  capture_output=True,
                                  text=True).stdout.strip(),
        "sources": {k: {"path": os.path.relpath(v, REPO),
                        "sha256": sha256(v)} for k, v in src.items()},
        "points": {k: len(v) for k, v in (
            ("path1_intraC", p1_intra[0]), ("path1_interC", p1_inter[0]),
            ("path1_interD", p1_intd[0]), ("path2_intraC", p2_intra[0]),
            ("path2_interC", p2_inter[0]), ("path2_interD", p2_intd[0]))},
        "dropped_zero_bw": "cells with achieved bandwidth 0 (the zero-load "
                           "anchor); a log x axis has no place for them, the "
                           "same rule the path2 set uses",
        "xlim_gb_s_panel_a": list(XLIM),
        "xlim_gb_s_panel_b": list(XLIM_B),
        "ylim_ns_panel_b": list(YLIM_B),
        "outside_panel_b_window": {
            n: sum(1 for x, y in zip(xs, ys)
                   if x < XLIM_B[0] or x > XLIM_B[1]
                   or y < YLIM_B[0] or y > YLIM_B[1])
            for n, xs, ys in (("path2_intraC", p2_intra[0], p2_intra[1]),
                              ("path2_interC", p2_inter[0], p2_inter[1]),
                              ("path2_interD", p2_intd[0], p2_intd[1]))},
    }
    with open(base + "_provenance.json", "w") as f:
        json.dump(prov, f, indent=2)

    print("wrote %s.pdf / .png" % base)
    for k, v in prov["points"].items():
        print("  %-14s %d points" % (k, v))
    return 0


if __name__ == "__main__":
    sys.exit(main())
