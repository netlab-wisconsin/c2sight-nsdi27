#!/usr/bin/env python3
"""
plot_path1_xsnp — WHERE a path1 load is served from, under each interference
condition.

The latency figure (plot_path1_interf.py) says a third party WRITING the
victim's lines costs +25 to +36 ns while the same party reading them is free.
This figure says why, from the victim core's own retired-load source counters.

y is MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD per hop: the share of the victim's loads
served by a cross-core HitM snoop -- data handed over from another core's
cache rather than read out of the L3.  A load served that way is counted under
neither L3_HIT nor L3_MISS, so under the default `levels` event set it shows
up only as an unexplained shortfall; this set names it.

L3_MISS is NOT drawn.  It stays below the value printed in the caption across
every condition and every rate, and a flat line on zero would only crowd the
frame -- the point is that the refill never reaches memory, and one number
says that better than a line.

STYLE: doc/writing/plots/PLOT_STYLE.md via paperstyle.py.  Palette and marker
per condition are the SAME as the latency figure, so the two read as one pair.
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
    dict(key="none",     label="None",  color="#52514e", mk="o"),
    dict(key="ring_rd",  label="CC rd", color="#E69F00", mk="^"),
    dict(key="ring_wr",  label="CC wr", color="#D55E00", mk="D"),
]
ROWS = [dict(key="intraC", title="IntraC"), dict(key="interC", title="InterC")]

LW, ELW, CAPSIZE = 1.8, 0.9, 2.0
TOP_PAD_IN, BOTTOM_PAD_IN, RIGHT = 0.15, 0.64, 0.985
XLIM, YLIM = (8.0, 300.0), (0.0, 0.85)


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for c in iter(lambda: f.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()


def read_row(p):
    """(x GB/s, XSNP_FWD/hop, max L3_MISS/hop seen).  Drops x<=0."""
    xs, ys, miss = [], [], 0.0
    for r in csv.DictReader(open(p)):
        x = float(r["achieved_bw_gb_s_median"])
        m = float(r.get("co_miss_per_hop_median", r.get("co_miss_per_hop", -1)))
        if m > miss:
            miss = m
        if x <= 0.0:
            continue
        xs.append(x)
        ys.append(float(r.get("co_l1_per_hop_median", r.get("co_l1_per_hop", 0))))
    return xs, ys, miss


def fmt(v, _pos):
    return "%d" % round(v)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        print("usage: plot_path1_xsnp.py <analysis-dir>")
        return 2
    andir = sys.argv[1].rstrip("/")
    out_dir = os.path.join(andir, "figs")
    os.makedirs(out_dir, exist_ok=True)

    src, data, worst_miss = {}, {}, 0.0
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
                print("EMPTY %s -- no cells; the run is incomplete" % f)
                return 1
            worst_miss = max(worst_miss, data[k][2])

    apply_design_rc()
    fig, axes = plt.subplots(1, 2, figsize=(FIG_W_DESIGN, FIG_H_PAIR))
    fig.subplots_adjust(top=1.0 - TOP_PAD_IN / FIG_H_PAIR,
                        bottom=BOTTOM_PAD_IN / FIG_H_PAIR, right=RIGHT,
                        wspace=0.30)

    for ax, row in zip(axes, ROWS):
        ax.set_xscale("log", base=2)
        ax.grid(True, which="major", zorder=0)
        ax.set_axisbelow(True)
        ax.set_xlim(*XLIM)
        ax.set_ylim(*YLIM)
        ax.set_xlabel("Access BW (GB/s)", fontsize=FS_D_X_AXIS)
        ax.xaxis.set_major_locator(FixedLocator([16, 64, 256]))
        ax.xaxis.set_major_formatter(FuncFormatter(fmt))
        ax.yaxis.set_major_locator(FixedLocator([0.0, 0.2, 0.4, 0.6, 0.8]))
        ax.tick_params(labelsize=FS_D_TICK)
        for c in COND:
            xs, ys, _ = data["%s_%s" % (row["key"], c["key"])]
            ax.plot(xs, ys, color=c["color"], lw=LW, marker=c["mk"], ms=3.4,
                    zorder=5)
        ax.annotate(row["title"], xy=(0.97, 0.05), xycoords="axes fraction",
                    ha="right", va="bottom", fontsize=FS_D_ANNOT, color=INK,
                    zorder=6)
        frame_axes_design(ax)

    axes[0].set_ylabel("HitM Loads per Hop", fontsize=FS_D_Y_AXIS)
    handles = [Line2D([], [], color=c["color"], lw=LW, marker=c["mk"], ms=3.4,
                      label=c["label"]) for c in COND]
    leg = axes[0].legend(handles=handles, loc="center left", ncol=1,
                         **LEGEND_KW_TIGHT)
    frame_legend_design(leg)
    leg.set_zorder(10)
    fit_left_margin(fig, axes[0])

    base = os.path.join(out_dir, "path1_xsnp")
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
        "worst_l3_miss_per_hop": worst_miss,
        "note": "y is MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD per hop. L3_MISS is not "
                "drawn; its worst value over every cell is recorded above and "
                "belongs in the caption.",
    }
    with open(base + "_provenance.json", "w") as f:
        json.dump(prov, f, indent=2)
    print("wrote %s.pdf / .png" % base)
    print("  worst L3_MISS/hop over every cell: %.4f" % worst_miss)
    return 0


if __name__ == "__main__":
    sys.exit(main())
