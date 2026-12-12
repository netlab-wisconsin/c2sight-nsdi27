#!/usr/bin/env python3
"""Are the two eviction triggers the same engine?  One figure, side by side.

The DCOH evicts a line for two unrelated reasons: an EXPLICIT flush command, and
a CAPACITY eviction forced by an allocation into a full set. Whether those share
one engine was open ("Arm D flush != Arm B capacity path",
doc/opened_issues/todolist.md), and it mattered because every flush-derived
number in this project was labelled explicit-path-only until it closed.

Both arms are measured on the same instrument (the TGEN task timer, FPGA 400 MHz
PLD clock, device frame) with the same victim states, so the two columns of this
chart are directly comparable:

  explicit  = the single-line flush, minus the 97 ns no-op floor (the CXL_I
              corner). Subtracting the floor is what turns a task time into the
              eviction's own cost.
  capacity  = the extra time an allocating device read takes when the set it
              lands in is already full, i.e. median(full) - median(empty), both
              from the same run.

The HDM half is the discriminator and the reason this figure is worth drawing:
an HDM clean eviction is free and an HDM dirty one costs a media writeback, and
if the two triggers agree there -- to the nanosecond, on a three-point signature
-- they are not two engines that happen to look alike.

Visual language matches plot_flush_bars.py (median bars, hatch, value labels).
No IQR whisker here: the two arms carry different sample counts and one of them
is a difference of two medians, so a whisker would imply a spread neither number
has. The verdict lives in the pairing, not in the dispersion.

Usage:
    python3 plot_evict_engine.py --flush-run <cacheline_state_lat run dir> \\
        --cap-host <flush_walk_probe capacity run> \\
        --cap-hdm  <flush_walk_probe capacity run> --out <file.png>
"""
from __future__ import annotations

import argparse
import csv
import os
import sys

import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

STATES = ["S", "E", "M"]
STATE_FULL = {"S": "Shared", "E": "Exclusive", "M": "Modified"}
# One colour per TRIGGER, not per state: the question is whether the two
# triggers agree, so the eye must group by trigger.
TRIG_COLOR = {"explicit": "#1f77b4", "capacity": "#d62728"}
TRIG_LABEL = {"explicit": "explicit flush  (single-line, − 97 ns no-op floor)",
              "capacity": "capacity eviction  (forced by an allocating read)"}
BAR_W = 0.38
GROUP_GAP = 1.0


def flush_nets(run_dir):
    """{home: {state: net_ns}} from a cacheline_state_lat run's op=F corners.

    net = median − the CXL_I median of the SAME home. The I corner is the
    matched no-op control: same op, same MMIO count, nothing to evict.
    """
    med = {}
    with open(os.path.join(run_dir, "case_summary.csv")) as fh:
        for r in csv.DictReader(fh):
            if r["op"] != "F" or r["op_node"] != "CXL":
                continue
            med[(r["home"], r["start_state"])] = float(r["median_ns"])
    out = {}
    for (home, st), v in med.items():
        floor = med.get((home, "I"))
        if floor is None or st == "I":
            continue
        out.setdefault(home, {})[st] = v - floor
    return out


def cap_nets(run_dir):
    """{state: net_ns} at the deepest occupancy of a capacity-mode run."""
    best = {}
    with open(os.path.join(run_dir, "result.csv")) as fh:
        for r in csv.DictReader(fh):
            st, occ = r["start_state"], int(float(r["occ_lines"]))
            if st == "I" or occ == 0:
                continue
            if st not in best or occ > best[st][0]:
                best[st] = (occ, float(r["net_ns"]))
    return {k: v[1] for k, v in best.items()}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--flush-run", required=True)
    ap.add_argument("--cap-host", required=True)
    ap.add_argument("--cap-hdm", required=True)
    ap.add_argument("--flush-home", default="S1",
                    help="which home's flush corners to pair with the host "
                         "capacity run (default S1, the device's own socket)")
    ap.add_argument("--out", required=True)
    args = ap.parse_args(argv)

    fl = flush_nets(os.path.abspath(args.flush_run))
    panels = [
        ("host-memory cache", fl.get(args.flush_home, {}), cap_nets(os.path.abspath(args.cap_host))),
        ("HDM cache",         fl.get("HDM", {}),           cap_nets(os.path.abspath(args.cap_hdm))),
    ]
    if not any(p[1] for p in panels):
        print("no op=F corners found in --flush-run", file=sys.stderr)
        return 1

    fig, ax = plt.subplots(figsize=(11.5, 6.4))
    xticks, xlabels, centers, x, ymax = [], [], [], 0.0, 0.0
    for _, exp, cap in panels:
        xs = []
        for st in STATES:
            if st not in exp and st not in cap:
                continue
            for k, (src, off) in enumerate((("explicit", -BAR_W / 2),
                                            ("capacity", BAR_W / 2))):
                v = (exp if src == "explicit" else cap).get(st)
                if v is None:
                    continue
                ax.bar(x + off, v, width=BAR_W, color=TRIG_COLOR[src],
                       edgecolor="black", linewidth=0.5, hatch="//")
                ax.annotate(f"{v:.0f}", xy=(x + off, max(v, 0)), xytext=(0, 2),
                            textcoords="offset points", ha="center", va="bottom",
                            fontsize=9.5, color="0.15")
                ymax = max(ymax, v)
            xticks.append(x); xlabels.append(st); xs.append(x)
            x += 1.0
        centers.append(sum(xs) / len(xs) if xs else x)
        x += GROUP_GAP

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, fontsize=11, family="monospace")
    for (name, _, _), cx in zip(panels, centers):
        ax.annotate(name, xy=(cx, 0), xycoords=("data", "axes fraction"),
                    xytext=(0, -30), textcoords="offset points",
                    ha="center", va="top", fontsize=11, fontweight="bold")

    # The HDM panel is the verdict, so say what it shows rather than making the
    # reader subtract two label pairs by eye.
    hdm_exp, hdm_cap = panels[1][1], panels[1][2]
    if hdm_exp and hdm_cap:
        same = all(abs(hdm_exp.get(s, -1) - hdm_cap.get(s, -2)) < 1.0
                   for s in STATES if s in hdm_exp and s in hdm_cap)
        if same:
            ax.annotate("HDM: the two triggers agree to the nanosecond on all "
                        "three states\n(clean evictions free, dirty = the media "
                        "writeback) → one engine",
                        xy=(0.985, 0.96), xycoords="axes fraction",
                        ha="right", va="top", fontsize=9, color="0.20",
                        bbox=dict(boxstyle="round", fc="#fffbe6", ec="0.6", alpha=0.95))

    ax.set_ylim(0, max(ymax * 1.30, 1.0))
    ax.margins(x=0.03)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("eviction cost (ns)   ·   device/FPGA clock")
    ax.set_title("One eviction engine, two triggers  —  explicit flush vs "
                 "capacity eviction\n"
                 "same timer, same window, same victim states; only the trigger "
                 "differs")
    ax.legend(handles=[Patch(facecolor=TRIG_COLOR[k], edgecolor="black",
                             hatch="//", label=TRIG_LABEL[k])
                       for k in ("explicit", "capacity")],
              title="what forced the eviction", fontsize=9, title_fontsize=9,
              loc="upper left", framealpha=0.95)

    fig.tight_layout()
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    fig.savefig(args.out, dpi=140, bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
