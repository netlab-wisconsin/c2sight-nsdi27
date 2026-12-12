#!/usr/bin/env python3
"""Bar chart of device-flush (eviction) latency for a cacheline_state_lat run.

The stock plot_cacheline_state_bar.py only iterates op in {R,W}; the device
flush op (op=F, `--op F`, a CleanEvict* extended op) needs its own chart. This
draws one grouped bar chart of the `*.CXL_{S,E,M}.CXL_F` corners:

  * x grouped by cacheline home (S0, S1, HDM), gap between homes;
  * within a home, one bar per seeded device state (S, E, M);
  * bar = median FPGA-clock latency (ns), whisker = p25..p75 IQR;
  * value label on top.

Same visual language as bar_S_R.png (median + IQR whisker + value labels), and
the same FIXED y scale from latency_bar_scale.py, so a bar here is exactly as
tall as the same latency in bar_S_R.png. The flush corners are all
start_node=CXL / op_node=CXL, so the varying axis is the seeded state rather
than the node pair.

Usage:
    python3 plot_flush_bars.py <run_dir> --out <file.png> [--ymax NS]
"""
from __future__ import annotations

import argparse
import csv
import os

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

# the repo-wide fixed y scale (same ns -> same bar height in every chart)
# The shared plotting/trace helpers live in python/lib/ because more than one
# investigation imports them. Same reason src/platform/ exists on the C side.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import latency_bar_scale as ybar

HOMES = ["S0", "S1", "HDM"]
# I is the no-op floor: flushing an already-invalid line. It is a real corner, not
# a placeholder -- it is the only way to price the flush op's own overhead, and
# subtracting it turns every other bar into a pure eviction cost. A run without
# I rows simply draws three bars per home, exactly as before.
STATES = ["I", "S", "E", "M"]
STATE_FULL = {"I": "Invalid (no-op floor)", "S": "Shared",
              "E": "Exclusive", "M": "Modified"}
STATE_COLOR = {"I": "#7f7f7f", "S": "#1f77b4",
               "E": "#ff7f0e", "M": "#d62728"}

# socket display remap (LABELS ONLY): S0->RS (remote socket), S1->LS (local socket).
# HOMES / data-key lookups stay S0/S1; only text drawn into the chart is remapped.
_SOCK_DISP = {"S0": "RS", "S1": "LS"}


def disp_node(tok):
    return _SOCK_DISP.get(tok, tok)

GROUP_GAP = 1.2
BAR_W = 0.86


def load_flush(run_dir):
    """{(home,state): latency_ns array} for the op=F corners of a run."""
    out = {}
    csum = os.path.join(run_dir, "case_summary.csv")
    with open(csum) as fh:
        for row in csv.DictReader(fh):
            if row["op"] != "F" or row["op_node"] != "CXL":
                continue
            case = row["case"]
            lat_path = os.path.join(run_dir, "raw", case, "latencies.csv")
            lats = []
            if os.path.isfile(lat_path):
                with open(lat_path) as lf:
                    for r in csv.DictReader(lf):
                        try:
                            lats.append(float(r["latency_ns"]))
                        except (KeyError, ValueError):
                            pass
            if not lats:                       # fall back to the summary median
                lats = [float(row["median_ns"])]
            out[(row["home"], row["start_state"])] = np.array(lats)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--out", required=True, help="output PNG path")
    # Default title names the states the run actually swept, so a run with the I
    # floor and one without cannot end up with the same caption.
    ap.add_argument("--title", default=None)
    ybar.add_ymax_arg(ap)
    args = ap.parse_args(argv)
    y_max = ybar.parse_ymax(ap, args.ymax)

    data = load_flush(os.path.abspath(args.run_dir))
    if not data:
        ap.error("no op=F corners found in the run dir")

    homes = [h for h in HOMES if any(k[0] == h for k in data)]
    fig, ax = plt.subplots(figsize=(11, ybar.fig_height_in()))

    xticks, xlabels, centers, x, ymax = [], [], [], 0.0, 0.0
    for home in homes:
        xs = []
        for st in STATES:
            lat = data.get((home, st))
            if lat is None:
                continue
            p25, p50, p75 = (float(v) for v in np.percentile(lat, [25, 50, 75]))
            ax.bar(x, p50, width=BAR_W, color=STATE_COLOR[st], edgecolor="black",
                   linewidth=0.5, hatch="//",
                   yerr=[[p50 - p25], [p75 - p50]],
                   error_kw=dict(ecolor="0.35", elinewidth=0.8, capsize=3, alpha=0.8))
            ax.annotate(f"{p50:.0f}", xy=(x, p75), xytext=(0, 2),
                        textcoords="offset points", ha="center", va="bottom",
                        fontsize=10, color="0.15")
            xticks.append(x); xlabels.append(st); xs.append(x)
            ymax = max(ymax, p75)
            x += 1.0
        centers.append(sum(xs) / len(xs) if xs else x)
        x += GROUP_GAP

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, fontsize=10, family="monospace")
    for home, cx in zip(homes, centers):
        ax.annotate(f"home={disp_node(home)}", xy=(cx, 0), xycoords=("data", "axes fraction"),
                    xytext=(0, -28), textcoords="offset points",
                    ha="center", va="top", fontsize=11, fontweight="bold")

    # Annotate the isolated costs. Prefer the I bar as the baseline when the run has
    # one: flushing an already-invalid line is a true no-op, so LS_S − I is the evict's
    # own cost with the op's fixed overhead removed. Fall back to the HDM bar (the
    # pre-2026-08-10 baseline) for older runs that swept only S/E/M.
    def _med(home, st):
        return float(np.median(data[(home, st)])) if (home, st) in data else None

    s1_s, hdm_s, floor_i = _med("S1", "S"), _med("HDM", "S"), _med("S1", "I")
    note = None
    if s1_s is not None and floor_i is not None:
        note = (f"flush op no-op floor (I) = {floor_i:.0f} ns\n"
                f"host round trip for the evict = LS_S − I = {s1_s - floor_i:.0f} ns\n"
                f"HDM clean evict = I exactly → free (stays device-local, IP UG p19)")
    elif s1_s is not None and hdm_s is not None:
        note = (f"host round trip for the evict\n= LS − HDM = {s1_s - hdm_s:.0f} ns "
                f"(HDM evict stays device-local, IP UG p19)")
    if note:
        ax.annotate(note,
                    xy=(0.015, 0.97), xycoords="axes fraction", ha="left", va="top",
                    fontsize=9, color="0.20",
                    bbox=dict(boxstyle="round", fc="#fffbe6", ec="0.6", alpha=0.9))

    if y_max is None:                       # --ymax auto: per-figure scale
        ax.set_ylim(0, max(ymax * 1.16, 1.0))
    ax.margins(x=0.02)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR   ·   FPGA clock")
    seen_states = [s for s in STATES if any(k[1] == s for k in data)]
    ax.set_title(args.title or
                 "Device flush (CleanEvict*) latency  —  "
                 "*.CXL_{%s}.CXL_F   (device/FPGA clock)" % ",".join(seen_states))
    ax.legend(handles=[Patch(facecolor=STATE_COLOR[s], edgecolor="black", hatch="//",
                             label=f"{s} — {STATE_FULL[s]}") for s in STATES],
              title="seeded device state", fontsize=9, title_fontsize=9,
              loc="upper right", framealpha=0.95)
    # fixed y scale + fixed axes-box height (do NOT tight_layout after this)
    ybar.apply(fig, ax, y_max=y_max, data_max=ymax, what=os.path.basename(args.out))
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    fig.savefig(args.out, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
