#!/usr/bin/env python3
"""Latency PDF for the device-flush (op=F) corners of a cacheline_state_lat run.

The stock plot_cacheline_state_pdf.py iterates op in {R,W} only, so the flush
corners never reach a density plot -- this is their twin, in the same visual
language (one dashed curve per corner, own-KDE, legend carrying the median and
n). It exists for one reason the bar chart cannot serve: the flush corners are
FPGA-clock timed, and their distributions are near-degenerate. Whether a corner
is a single spike (a fixed-cost path) or has a second mode (a path that
sometimes takes an extra round trip) is a mechanism claim, and the bar chart's
median+IQR hides it -- an IQR of 0 looks identical to an IQR of 0 with a 3%
tail 200 ns out.

The KDE, the bandwidth floor and the y-cap logic are imported from the stock
plotter rather than re-derived, so both figures answer "what does this
distribution look like" the same way.

Usage:
    python3 plot_flush_pdf.py <run_dir> --out <file.png>
"""
from __future__ import annotations

import argparse
import os
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

# Sibling import: this script's own directory is on sys.path when it is run
# directly, but not when it is imported, so make the dependency explicit.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from plot_cacheline_state_pdf import (      # noqa: E402
    gaussian_kde, read_corner, disp_corner, display_corner,
)

# Same seeded-state palette as plot_flush_bars.py -- a state must not change
# colour between the two figures of the same run.
STATE_COLOR = {"I": "#7f7f7f", "S": "#1f77b4", "E": "#ff7f0e", "M": "#d62728"}
HOME_LS = {"S0": (0, (5, 2)), "S1": "-", "HDM": (0, (1, 1.4))}
HOME_ORDER = {"S0": 0, "S1": 1, "HDM": 2}
STATE_ORDER = {"I": 0, "S": 1, "E": 2, "M": 3}


def collect_flush(run_dir):
    """[(meta, latencies)] for every op=F corner, ordered home-major."""
    out = []
    bases = [b for b in (os.path.join(run_dir, "raw"), run_dir) if os.path.isdir(b)]
    seen = set()
    for base in bases:
        for name in sorted(os.listdir(base)):
            if name in seen:
                continue
            d = os.path.join(base, name)
            csv_path = os.path.join(d, "latencies.csv")
            if not os.path.isdir(d) or not os.path.isfile(csv_path):
                continue
            seen.add(name)
            got = read_corner(csv_path)
            if got is None:
                continue
            meta, lat = got
            if meta["op"] != "F" or meta["op_node"] != "CXL":
                continue
            meta["case"] = name
            out.append((meta, lat))
    out.sort(key=lambda ml: (HOME_ORDER.get(ml[0]["home"], 9),
                             STATE_ORDER.get(ml[0]["start_state"], 9)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--out", required=True, help="output PNG path")
    args = ap.parse_args(argv)

    corners = collect_flush(os.path.abspath(args.run_dir))
    if not corners:
        print("no op=F corners found in the run dir", file=sys.stderr)
        return 1

    # Robust x-window: flush corners are tight, so a plain min/max would leave
    # most of the axis empty; the 0.2/99 percentile pool is what the stock
    # plotter uses and it keeps the rare long sample from stretching the axis.
    pooled = np.concatenate([lat for _, lat in corners])
    lo = max(0.0, float(np.percentile(pooled, 0.2)) - 20.0)
    hi = max(float(np.percentile(lat, 99.0)) for _, lat in corners) * 1.05 + 20.0
    if hi <= lo:
        hi = lo + 1.0
    grid = np.linspace(lo, hi, 512)

    fig, ax = plt.subplots(figsize=(13, 7.5))
    peaks = []
    for meta, lat in corners:
        dens = gaussian_kde(lat, grid)
        peaks.append(float(dens.max()))
        st, home = meta["start_state"], meta["home"]
        label = (f"{disp_corner(display_corner(meta['case']))}  "
                 f"(med {float(np.median(lat)):.0f} ns, n={lat.size})")
        ax.plot(grid, dens, lw=1.8, alpha=0.9,
                color=STATE_COLOR.get(st, "0.4"),
                ls=HOME_LS.get(home, "-"), label=label)

    # Device corners with zero variance produce a very tall, very narrow spike
    # that would flatten every other curve. Cap the axis and say so, rather than
    # letting one degenerate corner decide the scale for all of them.
    peaks = np.asarray(peaks)
    y_cap = float(np.percentile(peaks, 70)) * 1.6
    clipped = int(np.sum(peaks > y_cap))
    if clipped and peaks.max() > 2.0 * y_cap:
        ax.set_ylim(0, y_cap)
        ax.text(0.99, 0.50,
                f"{clipped} corner(s) peak above axis\n(tall+narrow = very low "
                f"variance;\nsee legend medians)",
                transform=ax.transAxes, ha="right", va="top", fontsize=7,
                color="0.35", style="italic")
    else:
        ax.set_ylim(bottom=0)

    ax.set_xlabel("latency (ns)")
    ax.set_ylabel("probability density (1/ns)")
    ax.set_title("Device flush latency PDF  —  *.CXL_{I,S,E,M}.CXL_F   "
                 "(device/FPGA clock)")
    ax.grid(True, alpha=0.25)

    leg = ax.legend(fontsize=7.6, loc="upper left", bbox_to_anchor=(1.01, 1.0),
                    borderaxespad=0.0, ncol=1,
                    title="corner  (home.startnode_state.opnode_op)",
                    title_fontsize=8)
    leg._legend_box.align = "left"
    ax.add_artist(leg)
    ax.legend(handles=[Line2D([], [], color="0.35", ls=HOME_LS[h],
                              label=f"home={ {'S0':'RS','S1':'LS'}.get(h,h) }")
                       for h in ("S0", "S1", "HDM")],
              fontsize=7, loc="upper right", framealpha=0.9)

    fig.tight_layout()
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    fig.savefig(args.out, dpi=140, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
