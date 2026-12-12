#!/usr/bin/env python3
"""One figure for an sf_evict_ack run: what the eviction costs the inserter,
and what it costs the CHA.

Design spec: doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md (v2) section 7.
Results doc:  doc/closed_issues/sf_evict_ack/README.md.

Two panels, because the answer has two halves that disagree with each other
and a single panel would let a reader take either one for the whole story:

  left    lat_ins as seen by the inserting core -- median with a p25/p75 box,
          the evicting trials against their contemporaneous control at the
          same fill.  If the inserter waited for the back-invalidation this
          panel would separate by hundreds of ns.  It does not.

  right   the same trials' TOR_OCCUPANCY.IA at cha_X, i.e. how long the CHA
          itself stayed busy.  This is the only place the wait is visible,
          and it is what makes the answer "off the critical path" rather than
          "no wait at all".

Latency is median + p25/p75 throughout, never mean +/- sd: the TSC tail here
is heavy and one interrupt moves a mean.  Furniture (canvas, type, frame,
grid, legend) comes from doc/writing/plots/paperstyle.py -- never re-typed.

    python3 python/experiments/sf_evict_ack/plot_d_ack.py <run_dir>
"""

import argparse
import csv
import json
import os
import statistics as st
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "..", "doc", "writing", "plots"))

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                       # noqa: E402
from paperstyle import (apply_paper_rc, frame_axes, LEGEND_KW,   # noqa: E402
                        INK, FS_AXIS, FS_TICK, COL_W_IN)

# One colour per outcome class. Kept to three so the pair reads at a glance;
# validated for CVD by the dataviz skill's checker before being pasted here.
C_EVICT = "#1f6feb"      # the timed load evicted the device's entry
C_CTRL = "#8a8f98"       # same fill, no device, so it evicted nothing
C_TOR = "#c2410c"        # the CHA-side reading


def load(run_dir):
    with open(os.path.join(run_dir, "result.csv")) as f:
        rows = list(csv.DictReader(f))
    with open(os.path.join(run_dir, "manifest.json")) as f:
        man = json.load(f)
    return rows, man


def sel(rows, row, n, ev, col):
    return [float(r[col]) for r in rows
            if r["row"] == row and int(r["fill_n"]) == n
            and (ev is None or r["evicted_by"] == ev)
            and (int(r["gate_flags"]) & 256)]          # A6: not an outlier


def box(ax, x, v, color, label=None, scale=1.0):
    """Median dot with a p25/p75 whisker -- the repo's latency convention."""
    if len(v) < 8:
        return
    v = sorted(x_ * scale for x_ in v)
    q = st.quantiles(v, n=4)
    ax.vlines(x, q[0], q[2], color=color, lw=1.4, zorder=2)
    ax.plot([x], [st.median(v)], "o", color=color, ms=3.4, zorder=3,
            label=label, markeredgecolor="white", markeredgewidth=0.5)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run_dir")
    ap.add_argument("--row", default="dev_e", help="device row to plot")
    a = ap.parse_args()

    rows, man = load(a.run_dir)
    ratio = man.get("uncore_ratio_pinned", 0)
    ns_per_cyc = (1.0 / (ratio * 0.1)) if ratio else 0.0
    Ns = sorted({int(r["fill_n"]) for r in rows})

    apply_paper_rc()
    fig, axes = plt.subplots(1, 2, figsize=(COL_W_IN * 2.1, 1.75))

    # ---- left: what the inserting core sees ------------------------------
    # Only the fills where the timed load is REALLY the evictor carry the blue
    # series; MIN_N samples, so a 2 % tail at the edge of the step does not
    # draw a point that looks as solid as the 2359-trial one next to it.
    MIN_N = 200
    ax = axes[0]
    # CATEGORICAL x. The ladder is 0,22,23,24,25,28: on a linear axis the four
    # points that matter collide while two thirds of the width holds nothing.
    # The value axis still anchors at 0 -- that rule is about magnitudes, and
    # a list of fill sizes is not one.
    xpos = {n: i for i, n in enumerate(Ns)}
    seen_ev = seen_ct = False
    for n in Ns:
        ev = sel(rows, a.row, n, "insert", "lat_ins_ns")
        ct = sel(rows, "none", n, None, "lat_ins_ns")
        if len(ev) >= MIN_N:
            box(ax, xpos[n] - 0.16, ev, C_EVICT,
                None if seen_ev else "timed load evicts the device entry")
            seen_ev = True
        if len(ct) >= MIN_N:
            box(ax, xpos[n] + 0.16, ct, C_CTRL,
                None if seen_ct else "same fill, no device: evicts nothing")
            seen_ct = True
    ax.set_xticks(list(xpos.values()))
    ax.set_xticklabels([str(n) for n in Ns])
    ax.set_xlim(-0.6, len(Ns) - 0.4)
    ax.set_xlabel("fill N (congruent lines held)", fontsize=FS_AXIS, color=INK)
    ax.set_ylabel("inserter latency (ns)", fontsize=FS_AXIS, color=INK)
    ax.set_ylim(0, None)                      # every axis anchors at 0
    ax.tick_params(labelsize=FS_TICK)
    frame_axes(ax)
    leg = ax.legend(**LEGEND_KW)
    if leg:
        leg.set_zorder(5)

    # ---- right: what the CHA sees ----------------------------------------
    ax = axes[1]
    # Every fill gets a bar, evicting or not, because the no-eviction fills ARE
    # the control: the residency must appear only where the eviction does.
    import random
    scale = ns_per_cyc if ns_per_cyc else 1.0
    xs, ys, err = [], [], [[], []]
    for n in Ns:
        ev = sel(rows, a.row, n, "insert", "tor_occ_ia")
        cls = "insert" if len(ev) >= MIN_N else "none"
        ev = sel(rows, a.row, n, cls, "tor_occ_ia")
        ct = sel(rows, "none", n, None, "tor_occ_ia")
        if len(ev) < MIN_N or len(ct) < MIN_N:
            continue
        rnd = random.Random(n)
        d = [st.median(rnd.choices(ev, k=len(ev))) - st.median(rnd.choices(ct, k=len(ct)))
             for _ in range(2000)]
        d.sort()
        m = (st.median(ev) - st.median(ct)) * scale
        xs.append(xpos[n])
        ys.append(m)
        err[0].append(max(0.0, m - d[50] * scale))
        err[1].append(max(0.0, d[1949] * scale - m))
    ax.bar(xs, ys, width=0.62, color=C_TOR, zorder=2)
    ax.errorbar(xs, ys, yerr=err, fmt="none", ecolor=INK, elinewidth=0.9,
                capsize=1.6, zorder=3)
    ax.axhline(0, color=INK, lw=0.8, zorder=1)
    ax.set_xticks(xs)
    ax.set_xticklabels([str(Ns[i]) for i in xs])
    ax.set_xlim(-0.6, len(Ns) - 0.4)
    ax.set_xlabel("fill N (congruent lines held)", fontsize=FS_AXIS, color=INK)
    ax.set_ylabel("extra CHA TOR busy (ns)" if ns_per_cyc
                  else "extra CHA TOR busy (uncore cyc)",
                  fontsize=FS_AXIS, color=INK)
    ax.tick_params(labelsize=FS_TICK)
    frame_axes(ax)

    fig.tight_layout(pad=0.3)
    out = os.path.join(a.run_dir, "analysis")
    os.makedirs(out, exist_ok=True)
    for ext in ("pdf", "png"):
        fig.savefig(os.path.join(out, f"d_ack.{ext}"), dpi=300)
    print(f"wrote {out}/d_ack.pdf and .png")
    return 0


if __name__ == "__main__":
    sys.exit(main())
