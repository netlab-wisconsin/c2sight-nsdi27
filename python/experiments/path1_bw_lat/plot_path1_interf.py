#!/usr/bin/env python3
"""
plot_path1_interf — path1 (cache-hit) curves under a third party, host read.

One panel per ROW (where the victim's lines are homed), one line per
INTERFERENCE CONDITION.  Same axes as the path1 no-interference figure:
achieved bandwidth on x, victim read latency on y, both log2, p50 with a
p25-p75 I-bar over the cell's 3 repetitions.

The question this figure answers: a cache hit is nearly immune to bandwidth
pressure (the no-interference figure).  What DOES cost it?

PALETTE.  Hue is the interference condition, and it is the SAME four colours
the path2 interference set uses, so a reader moving between the two sets does
not have to relearn them.  CVD check (Vienot-1999 + OKLab dE x100, all pairs):
normal 15.6 / protan 15.8 / deutan 12.3 / tritan 14.4 -> PASS (floor 8.0).

`behind` (path2's structure-only group) has no path1 analogue and is absent by
construction, not by omission -- see the probe README.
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
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_ANNOT)

COND = [
    dict(key="none",     label="None",   color="#52514e", mk="o"),
    dict(key="unrel_rd", label="Unrel.", color="#0072B2", mk="s"),
    dict(key="ring_rd",  label="CC rd",  color="#E69F00", mk="^"),
    dict(key="ring_wr",  label="CC wr",  color="#D55E00", mk="D"),
]
ROWS = [dict(key="intraC", title="IntraC"), dict(key="interC", title="InterC")]

LOG_BASE = 2
LW, ELW, CAPSIZE = 1.8, 0.9, 2.0
TOP_PAD_IN, BOTTOM_PAD_IN, RIGHT = 0.15, 0.64, 0.985
XLIM, YLIM = (8.0, 300.0), (20.0, 128.0)


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def read_row(p):
    xs, ys, lo, hi = [], [], [], []
    for r in csv.DictReader(open(p)):
        x = float(r["achieved_bw_gb_s_median"])
        if x <= 0.0:
            continue
        xs.append(x)
        ys.append(float(r["lat_p50_ns_median"]))
        lo.append(float(r["lat_p50_ns_p25"]))
        hi.append(float(r["lat_p50_ns_p75"]))
    return xs, ys, lo, hi


def fmt(v, _pos):
    return "%d" % round(v)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        print("usage: plot_path1_interf.py <analysis-dir>")
        return 2
    andir = sys.argv[1].rstrip("/")
    out_dir = os.path.join(andir, "figs")
    os.makedirs(out_dir, exist_ok=True)

    src, data = {}, {}
    for row in ROWS:
        for c in COND:
            k = "%s_%s" % (row["key"], c["key"])
            f = os.path.join(andir, "summary_%s.csv" % k)
            if not os.path.exists(f):
                print("MISSING %s" % f)
                return 1
            src[k] = f
            data[k] = read_row(f)
            if not data[k][0]:
                # An empty summary is what analyze.py writes for a run that
                # has not finished (header only).  Existence is NOT enough --
                # without this the figure silently draws that condition as
                # nothing at all, which reads as "no effect".
                print("EMPTY %s -- no cells; the run is incomplete" % f)
                return 1

    apply_design_rc()
    fig, axes = plt.subplots(1, 2, figsize=(FIG_W_DESIGN, FIG_H_PAIR))
    fig.subplots_adjust(top=1.0 - TOP_PAD_IN / FIG_H_PAIR,
                        bottom=BOTTOM_PAD_IN / FIG_H_PAIR, right=RIGHT,
                        wspace=0.30)

    for ax, row in zip(axes, ROWS):
        ax.set_xscale("log", base=LOG_BASE)
        ax.set_yscale("log", base=LOG_BASE)
        ax.grid(True, which="major", zorder=0)
        ax.set_axisbelow(True)
        ax.set_xlim(*XLIM)
        ax.set_ylim(*YLIM)
        ax.set_xlabel("Access BW (GB/s)", fontsize=FS_D_X_AXIS)
        ax.xaxis.set_major_locator(FixedLocator([16, 64, 256]))
        ax.xaxis.set_major_formatter(FuncFormatter(fmt))
        ax.yaxis.set_major_locator(FixedLocator([24, 32, 48, 64, 96]))
        ax.yaxis.set_major_formatter(FuncFormatter(fmt))
        ax.tick_params(labelsize=FS_D_TICK)
        for c in COND:
            xs, ys, lo, hi = data["%s_%s" % (row["key"], c["key"])]
            elo = [y - l for y, l in zip(ys, lo)]
            ehi = [h - y for y, h in zip(ys, hi)]
            ax.errorbar(xs, ys, yerr=[elo, ehi], color=c["color"], lw=LW,
                        marker=c["mk"], ms=3.4, elinewidth=ELW,
                        capsize=CAPSIZE, capthick=ELW, zorder=5)
        # Panel identity, bottom right: with two panels the reader cannot
        # tell IntraC from InterC otherwise, and the style guide keeps titles
        # off the canvas.  Bottom right is the only corner all four curves
        # leave empty.
        ax.annotate(row["title"], xy=(0.97, 0.05), xycoords="axes fraction",
                    ha="right", va="bottom", fontsize=FS_D_ANNOT, color=INK,
                    zorder=6)
        frame_axes_design(ax)

    axes[0].set_ylabel("Read Latency (ns)", fontsize=FS_D_Y_AXIS)
    handles = [Line2D([], [], color=c["color"], lw=LW, marker=c["mk"],
                      ms=3.4, label=c["label"]) for c in COND]
    # ncol=1, and the labels are abbreviated: the design canvas's font sizes
    # are calibrated for ONE full-width axes, so a 4-entry legend at ncol=2
    # overflows a half-canvas panel even with short labels (measured
    # 2026-08-20).  "center left" is the empty band between the three flat
    # curves at ~24 ns and the CC-wr curve at ~48.
    leg = axes[0].legend(handles=handles, loc="upper left", ncol=1,
                         **LEGEND_KW_TIGHT)
    frame_legend_design(leg)
    leg.set_zorder(10)
    fit_left_margin(fig, axes[0])

    base = os.path.join(out_dir, "path1_bw_lat_interf")
    fig.savefig(base + ".pdf")
    fig.savefig(base + ".png", dpi=300)

    prov = {
        "script": os.path.basename(__file__),
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "git_sha": subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO,
                                  capture_output=True, text=True).stdout.strip(),
        "sources": {k: {"path": os.path.relpath(v, REPO), "sha256": sha256(v)}
                    for k, v in src.items()},
        "points": {k: len(v[0]) for k, v in data.items()},
        "xlim_gb_s": list(XLIM), "ylim_ns": list(YLIM),
        "clipped": {k: sum(1 for x, y in zip(v[0], v[1])
                           if x < XLIM[0] or x > XLIM[1]
                           or y < YLIM[0] or y > YLIM[1])
                    for k, v in data.items()},
        "dropped_zero_bw": "cells with achieved bandwidth 0 (the zero-load "
                           "anchor); a log x axis has no place for them",
    }
    with open(base + "_provenance.json", "w") as f:
        json.dump(prov, f, indent=2)
    print("wrote %s.pdf / .png" % base)
    for k in sorted(prov["points"]):
        print("  %-18s %d points%s" % (
            k, prov["points"][k],
            "  (%d CLIPPED)" % prov["clipped"][k] if prov["clipped"][k] else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
