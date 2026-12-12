#!/usr/bin/env python3
"""The `B-relative` queue figure, drawn into one run's own `analysis/`.

Design spec: doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md
             section 7 (the figure contract this replaces the parent spec's
             panel (c) with)
Results owner: doc/opened_issues/rsf_ws_bwlat/README.md

WHY THE OLD PANEL IS GONE. The parent spec's queue panel plotted
`achieved_line_gbps -> sample_p50_ns`: one absolute x axis shared by six rows
whose ceilings differ by more than an order of magnitude. On that axis a row
that was never loaded and a row that never queued draw the same flat line, so
the panel could not tell them apart -- which is the whole reason H4 came back
NOT DECIDABLE. Here x is `target_fraction`, a fraction of the row's OWN
ceiling, and the two panels split the two things the old one conflated:

  (a) target_fraction -> achieved_fraction   does the row still deliver?
  (b) target_fraction -> p95 / floor_p95     does its tail inflate?

NO DUAL Y AXIS, and p50 is published beside p95 rather than instead of it: the
patch's section 5 lets a flat p50 stand next to an inflated p95 without either
one being suppressed.

FOUR MARKS, and none of them is carried by colour alone (PLOT_STYLE.md rule 1):

  filled marker    an ordinary rung
  hollow marker    `load_saturated` -- the row was asked for >= 95 % of its own
                   ceiling and delivered less. A RESULT, drawn, never dropped.
  '+' overlay      `pool_split` seen in that rung's cells
  'U' annotation   the row's unpaced endpoint, placed at the right-hand edge

THIS WRITES UNDER `log/` ONLY. Promoting a figure into
doc/writing/plots/ is a separate, human step.
"""

import argparse
import math
import os
import statistics
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(REPO, "doc", "writing", "plots"))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import reduce as R                                                # noqa: E402

# The three treatment anchors and the three 28 MB controls.
ANCHORS = ((R.TREATMENT, 12), (R.TREATMENT, 20), (R.TREATMENT, 28))
CONTROL_ROWS = (("s0_s0dram", 28), ("s0_s1dram", 28), ("s1_hdm", 28))

# The registered per-working-set colours from plot_rsf_ws_bwlat.py's validated
# set, reused so 12 / 20 / 28 MB mean the same thing on both figures.
QCOL = {12: "#1a5fa0", 20: "#c99418", 28: "#a83a2e"}
QMARK = {12: "o", 20: "s", 28: "D"}
CCOL = {"s0_s0dram": "#1a5fa0", "s0_s1dram": "#c99418", "s1_hdm": "#3d8f5c"}
CMARK = {"s0_s0dram": "o", "s0_s1dram": "s", "s1_hdm": "^"}
# The right-hand x position the unpaced endpoint is drawn at. It is NOT a
# `target_fraction` -- the unpaced cell asked for nothing -- so it sits past
# the last rung and is labelled `U`.
U_X = 1.25


def _med_iqr(vals):
    v = sorted(x for x in vals if x is not None and math.isfinite(x))
    if not v:
        return (None, 0.0, 0.0)
    if len(v) < 4:
        return (statistics.median(v), statistics.median(v) - min(v),
                max(v) - statistics.median(v))
    q = statistics.quantiles(v, n=4, method="inclusive")
    m = statistics.median(v)
    return (m, max(m - q[0], 0.0), max(q[2] - m, 0.0))


def series(rows, path, ws, key):
    """[(x, med, lo_err, hi_err, saturated, split)] for one queue row.

    `x` is the rung's `target_fraction`, or U_X for the unpaced endpoint. A
    rung is drawn hollow when the MAJORITY of its cells were `load_saturated`,
    which is the honest summary of a point that is a median over repetitions.
    """
    cells = R.relative_rows(rows, path, ws)
    byr = {}
    for r in cells:
        k = R._rung_key(r)
        if k is not None:
            byr.setdefault(k, []).append(r)
    out = []
    for k in sorted(byr, key=lambda z: (z == "U", z)):
        v = byr[k]
        m, lo, hi = _med_iqr([r.get(key) for r in v])
        if m is None:
            continue
        sat = sum(1 for r in v if r.get("load_saturated")) > len(v) / 2
        spl = any(r.get("pool_split") for r in v)
        out.append((U_X if k == "U" else float(k), m, lo, hi, sat, spl, k))
    return out


def _draw(ax, pts, colour, marker, label, dash=(None, None)):
    if not pts:
        return 0
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    bar = ax.errorbar(xs, ys, yerr=[[p[2] for p in pts], [p[3] for p in pts]],
                      color=colour, linewidth=1.0, elinewidth=0.7, capsize=1.6,
                      linestyle="-", marker="", zorder=3, label=label)
    # The dash goes on the connecting LINE, not on the error bars: errorbar()
    # returns (line, caps, bars) and reaching for ax.lines[-1] instead picks
    # up whichever artist happened to be added last.
    if dash[0] is not None and bar.lines and bar.lines[0] is not None:
        bar.lines[0].set_dashes(dash)
    for x, y, _lo, _hi, sat, spl, k in pts:
        ax.plot([x], [y], marker=marker, markersize=3.4, color=colour,
                markerfacecolor=("none" if sat else colour),
                markeredgecolor=colour, markeredgewidth=0.9, zorder=4)
        if spl:
            ax.plot([x], [y], marker="+", markersize=5.0, color=colour,
                    markeredgewidth=0.8, zorder=5)
        if k == "U":
            ax.annotate("U", (x, y), textcoords="offset points",
                        xytext=(3.0, 2.0), fontsize=5.0, color=colour)
    return 1


def draw(run_dir, rows, out_dir=None):
    """Write fig_relative_queue.{png,pdf}. Returns the paths written."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from paperstyle import (apply_paper_rc, frame_axes, FIG_W_FULL_IN,
                            FS_AXIS, GRID, INK, LEGEND_KW_TIGHT)

    apply_paper_rc()
    out_dir = out_dir or os.path.join(run_dir, "analysis")
    os.makedirs(out_dir, exist_ok=True)
    stem = os.path.join(out_dir, "fig_relative_queue")

    fig, axes = plt.subplots(2, 2, figsize=(FIG_W_FULL_IN * 2.4, 3.60))
    fig.subplots_adjust(left=0.075, right=0.995, top=0.930, bottom=0.100,
                        wspace=0.20, hspace=0.42)

    # --- (a) throughput plateau, treatment anchors --------------------------
    ax = axes[0][0]
    drew = 0
    for path, ws in ANCHORS:
        drew += _draw(ax, series(rows, path, ws, "achieved_fraction"),
                      QCOL[ws], QMARK[ws], f"{ws} MB")
    ax.plot([0, 1.15], [0, 1.15], color=GRID, linewidth=0.6, zorder=1,
            dashes=(2.0, 1.6))
    ax.set_xlabel("offered load (fraction of the row's own ceiling)",
                  fontsize=FS_AXIS)
    ax.set_ylabel("achieved / own ceiling", fontsize=FS_AXIS)
    ax.set_title("RS->HDM: does the row still deliver?", fontsize=FS_AXIS,
                 color=INK, pad=2)
    ax.set_xlim(left=0)
    ax.set_ylim(bottom=0)
    frame_axes(ax)
    if drew and ax.get_legend_handles_labels()[0]:
        ax.legend(loc="upper left", ncol=1, fontsize=5.6, **LEGEND_KW_TIGHT)

    # --- (b) tail inflation, treatment anchors ------------------------------
    ax = axes[0][1]
    for path, ws in ANCHORS:
        pts = series(rows, path, ws, "sample_p95_ns")
        floor = pts[0][1] if pts else None
        if not floor:
            continue
        norm = [(x, y / floor, lo / floor, hi / floor, s, p, k)
                for x, y, lo, hi, s, p, k in pts]
        _draw(ax, norm, QCOL[ws], QMARK[ws], f"{ws} MB")
    ax.axhline(R.KNEE_P95_REL, color=GRID, linewidth=0.6, zorder=1,
               dashes=(2.0, 1.6))
    ax.set_xlabel("offered load (fraction of the row's own ceiling)",
                  fontsize=FS_AXIS)
    ax.set_ylabel("p95 / this row's floor p95", fontsize=FS_AXIS)
    ax.set_title("RS->HDM: does its tail inflate?", fontsize=FS_AXIS,
                 color=INK, pad=2)
    ax.set_xlim(left=0)
    ax.set_ylim(bottom=0)
    frame_axes(ax)

    # --- (c) p50, so the tail is never published without the median ---------
    ax = axes[1][0]
    for path, ws in ANCHORS:
        _draw(ax, series(rows, path, ws, "sample_p50_ns"), QCOL[ws],
              QMARK[ws], f"{ws} MB")
    ax.set_xlabel("offered load (fraction of the row's own ceiling)",
                  fontsize=FS_AXIS)
    ax.set_ylabel("p50 latency (ns)", fontsize=FS_AXIS)
    ax.set_title("median, reported beside the tail", fontsize=FS_AXIS,
                 color=INK, pad=2)
    ax.set_xlim(left=0)
    ax.set_ylim(bottom=0)
    frame_axes(ax)

    # --- (d) the mechanism panel: NON-BLIND residency only ------------------
    # BOTH witnesses, because either one can be the blind one: S0 IPQ TOR
    # (solid) and S1 RRQ TOR (dashed), same colour per working set. A curve
    # that is absent here is a BLIND counter, which is "not asked" and never
    # "no queueing" (patch section 4).
    ax = axes[1][1]
    drew = 0
    for path, ws in ANCHORS:
        for key, pid, bit, dash in (("s0_ipq_tor_ns", "q_ipq_tor", 0x01,
                                     (None, None)),
                                    ("s1_rrq_tor_ns", "q_rrq", 0x08,
                                     (3.2, 1.4))):
            acc = R.relative_witness(rows, path, ws, key, pid, bit)
            pts = []
            for k in sorted(acc, key=lambda z: (z == "U", z)):
                m, lo, hi = _med_iqr(acc[k])
                if m is not None:
                    pts.append((U_X if k == "U" else float(k), m, lo, hi,
                                False, False, k))
            if not pts:
                continue
            drew += _draw(ax, pts, QCOL[ws], QMARK[ws],
                          f"{ws} MB {'IPQ' if bit == 0x01 else 'RRQ'}", dash)
    ax.set_xlabel("offered load (fraction of the row's own ceiling)",
                  fontsize=FS_AXIS)
    # THE AXIS KEEPS THE QUEUE NAMES. Patch section 7 forbids relabelling this
    # `RSF offered load` or an RSF request rate: it is the residency of TOR
    # entries in two named queues, and that is all it is.
    # SHORT ENOUGH TO FIT. A y label that runs past the panel is clipped by
    # the figure edge, so the queue names live in the title, where there is
    # room for them, and the axis keeps the one word that must not be lost.
    ax.set_ylabel("TOR residency (ns)", fontsize=FS_AXIS)
    ax.set_title("mechanism: non-blind IPQ (solid) / RRQ (dashed)",
                 fontsize=FS_AXIS, color=INK, pad=2)
    ax.set_xlim(left=0)
    ax.set_ylim(bottom=0)
    if not drew:
        ax.text(0.5, 0.5, "every IPQ residency cell was blind", ha="center",
                va="center", transform=ax.transAxes, fontsize=FS_AXIS,
                color=GRID)
    frame_axes(ax)

    fig.savefig(stem + ".pdf")
    fig.savefig(stem + ".png", dpi=300)
    plt.close(fig)

    # The three 28 MB controls, same scales, on their own sheet (patch 7).
    fig, axes = plt.subplots(1, 2, figsize=(FIG_W_FULL_IN * 2.4, 1.90))
    fig.subplots_adjust(left=0.075, right=0.995, top=0.880, bottom=0.200,
                        wspace=0.20)
    for path, ws in CONTROL_ROWS:
        _draw(axes[0], series(rows, path, ws, "achieved_fraction"),
              CCOL[path], CMARK[path], R.DISPLAY[path])
        pts = series(rows, path, ws, "sample_p95_ns")
        floor = pts[0][1] if pts else None
        if floor:
            _draw(axes[1], [(x, y / floor, lo / floor, hi / floor, s, p, k)
                            for x, y, lo, hi, s, p, k in pts],
                  CCOL[path], CMARK[path], R.DISPLAY[path])
    axes[0].set_ylabel("achieved / own ceiling", fontsize=FS_AXIS)
    axes[1].set_ylabel("p95 / this row's floor p95", fontsize=FS_AXIS)
    axes[1].axhline(R.KNEE_P95_REL, color=GRID, linewidth=0.6, zorder=1,
                    dashes=(2.0, 1.6))
    for ax in axes:
        ax.set_xlabel("offered load (fraction of the row's own ceiling)",
                      fontsize=FS_AXIS)
        ax.set_xlim(left=0)
        ax.set_ylim(bottom=0)
        frame_axes(ax)
    if axes[0].get_legend_handles_labels()[0]:
        axes[0].legend(loc="lower right", ncol=1, fontsize=5.6,
                       **LEGEND_KW_TIGHT)
    cstem = os.path.join(out_dir, "fig_relative_queue_controls")
    fig.savefig(cstem + ".pdf")
    fig.savefig(cstem + ".png", dpi=300)
    plt.close(fig)

    return [stem + ".png", stem + ".pdf", cstem + ".png", cstem + ".pdf"]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--run", required=True, help="a BR run directory")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    rows = R.load(a.run)
    if not any(R.is_relative(r) for r in rows):
        print("REFUSED: this run has no B-relative rows (queue_arm=relative). "
              "Use plot_rsf_ws_bwlat.py for a sweep A/C or B-common run.",
              file=sys.stderr)
        return 1
    for p in draw(a.run, rows, a.out):
        print(f"[plot] {p}")
    print("[plot] NOTE: this writes under log/ only. Promoting a figure is a "
          "separate, human step.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
