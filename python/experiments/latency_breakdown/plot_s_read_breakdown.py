#!/usr/bin/env python3
"""Stacked latency-breakdown of the whole ``*.*_S.*_R`` sweep (the bar_S_R chart).

This is the **breakdown twin** of ``plot_cacheline_state_bar.py``'s ``bar_S_R.png``.
There, each bar is one solid colour encoding its ``start_node -> op_node`` pair.
Here, every bar keeps the **same x position / label / home grouping**, but its
height is rebuilt as a **stack of coloured latency legs** — the symbolic
decomposition from ``doc/opened_issues/latency_breakdown.md`` (§8–§10).

So ``S0.S0_S.S0_R`` is no longer a single blue bar; it is ``t_floor`` (grey) +
``t_llc`` (blue), stacked. Every leg has one colour, shared across all 45 bars and
both clock domains, so you can read "where each corner's nanoseconds go".

Two of the legs (``t_devX``, ``Delta_hdmS``) are **Tier-2** in the doc: measured
corner-difference offsets, not clean physical legs. They are drawn **hatched** to
flag that they are inferred, not first-class components.

The stack height is the **predicted** total (sum of legs). The model-vs-measured
residual is drawn as a band so it is visible per bar: if predicted < measured a
solid red cap is added on top (unexplained extra latency); if predicted > measured
a hollow x-hatch overlays the over-predicted top band. A thin black tick marks the
measured median (from ``<run>/chart/chart_S_R.csv``). The three
``CXL_S.CXL_R-owned`` self-upgrade corners have no model in the doc; they are left
**un-decomposed** — drawn as a single dotted-grey "open" bar at the measured height.

Usage:
    python3 plot_s_read_breakdown.py <run_dir> [--out <dir>]
"""
from __future__ import annotations

import argparse
import csv
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

# the repo-wide fixed y scale, so this chart's bars are directly comparable with
# its twin bar_S_R.png (same ns -> same bar height). Lives one dir up in python/.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "lib"))
import latency_bar_scale as ybar

# ── the per-leg model (symbol -> ns / colour / label / tier-2 flag) ───────────
# ns values and the formula per corner come straight from
# latency_breakdown.md (§10 host-read / device-read legs). The CXL link round
# trip is ONE leg used in both directions: t_devrt (host->device snoop) ==
# D_link (device->host read) == 273 ns here. NOTE: the 2026-06-20 doc merge
# unified the device-read split (T_fill/T_dir/T_inv, L_hdm retired) and quotes
# the canonical R-run value t_devrt=275 (§8.1); this plot still draws the
# pre-merge H_shared/H_owned/L_hdm legs at 273 — update if you re-render.
FLOOR, REQ, LLC, UPI = "FLOOR", "REQ", "LLC", "UPI"
HDRAM, HHDM, LINK, DEVX = "HDRAM", "HHDM", "LINK", "DEVX"
SHARED, OWNED, LHDM, HDMS, DINT = "SHARED", "OWNED", "LHDM", "HDMS", "DINT"

# order = bottom->top stacking order so a leg always sits at the same height band
LEG = {
    FLOOR:  dict(ns=22,  order=0,  color="#9e9e9e", tier2=False,
                 sym="t_floor", expl="TSC bracket + fences"),
    REQ:    dict(ns=26,  order=1,  color="#9ecae1", tier2=False,
                 sym="t_req", expl="requester-CHA miss lookup (tag+SF)"),
    LLC:    dict(ns=22,  order=2,  color="#3182bd", tier2=False,
                 sym="t_llc", expl="one LLC-hit data leg (sibling/home fwd)"),
    UPI:    dict(ns=64,  order=3,  color="#9467bd", tier2=False,
                 sym="t_upi", expl="one UPI cross-socket round trip"),
    HDRAM:  dict(ns=67,  order=4,  color="#74c476", tier2=False,
                 sym="H_dram", expl="home: dir/SF + socket DRAM read"),
    HHDM:   dict(ns=360, order=5,  color="#238b45", tier2=False,
                 sym="H_hdm", expl="home: dir + HDM read over CXL.mem"),
    LINK:   dict(ns=273, order=6,  color="#fd8d3c", tier2=False,
                 sym="t_devrt / D_link", expl="CXL link round trip (1 leg, both dirs)"),
    DEVX:   dict(ns=35,  order=7,  color="#e377c2", tier2=True,
                 sym="t_devX", expl="clean-path remote join penalty (Tier-2)"),
    SHARED: dict(ns=130, order=8,  color="#17becf", tier2=False,
                 sym="H_shared", expl="device allocates Shared + dir update"),
    OWNED:  dict(ns=190, order=8.5, color="#0b6e75", tier2=False,
                 sym="H_owned", expl="invalidate sharers + grant ownership"),
    LHDM:   dict(ns=130, order=9,  color="#8c564b", tier2=False,
                 sym="L_hdm", expl="device reads its own HDM memory"),
    HDMS:   dict(ns=30,  order=10, color="#c49c94", tier2=True,
                 sym=r"\Delta_hdmS", expl="HDM device-S colocation residue (Tier-2)"),
    DINT:   dict(ns=120, order=11, color="#bcbd22", tier2=False,
                 sym="D_int", expl="device-internal read (tgen->DCOH->cache, no link)"),
}


def leg_label(k):
    """Legend label in the pattern  **name**(latency): explanation  — the name is
    bold via mathtext, the latency in parens, then the plain-text explanation."""
    L = LEG[k]
    sym = L["sym"].replace("_", r"\_").replace(" ", r"\ ")
    return rf"$\mathbf{{{sym}}}$({L['ns']}): {L['expl']}"

# ── per-corner decomposition (corner -> ordered leg list); None = open/no model ─
MODEL = {
    # §1.2 host holder, DRAM home — genuine S, no link leg
    "S0.S0_S.S0_R": [FLOOR, LLC],
    "S0.S1_S.S1_R": [FLOOR, LLC],
    "S1.S0_S.S0_R": [FLOOR, LLC],
    "S1.S1_S.S1_R": [FLOOR, LLC],
    "S0.S1_S.S0_R": [FLOOR, REQ, HDRAM],
    "S1.S0_S.S1_R": [FLOOR, REQ, HDRAM],
    "S0.S0_S.S1_R": [FLOOR, REQ, UPI, LLC],
    "S1.S1_S.S0_R": [FLOOR, REQ, UPI, LLC],
    # §1.3 host holder, HDM home — CXL.mem bypassed (served cache-to-cache)
    "HDM.S0_S.S0_R": [FLOOR, LLC],
    "HDM.S1_S.S1_R": [FLOOR, LLC],
    "HDM.S1_S.S0_R": [FLOOR, REQ, UPI, LLC],
    "HDM.S0_S.S1_R": [FLOOR, REQ, UPI, LLC],
    # §1.4 device holder (CXL_S) — pays the link leg, except the all-S0 shortcut
    "S0.CXL_S.S0_R": [FLOOR, REQ, HDRAM],                       # all-S0: snoop skipped
    "S0.CXL_S.S1_R": [FLOOR, REQ, UPI, HDRAM, LINK],
    "S1.CXL_S.S1_R": [FLOOR, REQ, HDRAM, LINK],
    "S1.CXL_S.S0_R": [FLOOR, REQ, UPI, HDRAM, LINK, DEVX],
    "HDM.CXL_S.S1_R": [FLOOR, REQ, HHDM, HDMS],
    "HDM.CXL_S.S0_R": [FLOOR, REQ, UPI, HHDM, HDMS],
    # §2.2 device reads of a host-held line (host-analog + link + hint [+ L_hdm])
    "S0.S0_S.CXL_R-nc":      [FLOOR, REQ, UPI, LLC, LINK],
    "S0.S0_S.CXL_R-shared":  [FLOOR, REQ, UPI, LLC, LINK, SHARED],
    "S0.S0_S.CXL_R-owned":   [FLOOR, REQ, UPI, LLC, LINK, OWNED],
    "S0.S1_S.CXL_R-nc":      [FLOOR, LLC, LINK],
    "S0.S1_S.CXL_R-shared":  [FLOOR, LLC, LINK, SHARED],
    "S0.S1_S.CXL_R-owned":   [FLOOR, LLC, LINK, OWNED],
    "S1.S0_S.CXL_R-nc":      [FLOOR, REQ, HDRAM, LINK],
    "S1.S0_S.CXL_R-shared":  [FLOOR, REQ, HDRAM, LINK, SHARED],
    "S1.S0_S.CXL_R-owned":   [FLOOR, REQ, HDRAM, LINK, OWNED],
    "S1.S1_S.CXL_R-nc":      [FLOOR, LLC, LINK],
    "S1.S1_S.CXL_R-shared":  [FLOOR, LLC, LINK, SHARED],
    "S1.S1_S.CXL_R-owned":   [FLOOR, LLC, LINK, OWNED],
    "HDM.S0_S.CXL_R-nc":     [FLOOR, REQ, UPI, LLC, LINK, LHDM],
    "HDM.S0_S.CXL_R-shared": [FLOOR, REQ, UPI, LLC, LINK, SHARED, LHDM],
    "HDM.S0_S.CXL_R-owned":  [FLOOR, REQ, UPI, LLC, LINK, OWNED, LHDM],
    "HDM.S1_S.CXL_R-nc":     [FLOOR, LLC, LINK, LHDM],
    "HDM.S1_S.CXL_R-shared": [FLOOR, LLC, LINK, SHARED, LHDM],
    "HDM.S1_S.CXL_R-owned":  [FLOOR, LLC, LINK, OWNED, LHDM],
    # §2.3 device self-read of its own S copy — hits device cache, no link
    "S0.CXL_S.CXL_R-nc":      [DINT],
    "S1.CXL_S.CXL_R-nc":      [DINT],
    "S0.CXL_S.CXL_R-shared":  [DINT],
    "S1.CXL_S.CXL_R-shared":  [DINT],
    "HDM.CXL_S.CXL_R-nc":     [DINT],
    "HDM.CXL_S.CXL_R-shared": [DINT],
    # §2.3 outliers — S->owned self-upgrade, no model in the doc (left open)
    "S0.CXL_S.CXL_R-owned":  None,
    "S1.CXL_S.CXL_R-owned":  None,
    "HDM.CXL_S.CXL_R-owned": None,
}

# ── x-layout: identical to bar_S_R.png (home block -> start_node -> op column) ──
HOMES = ["S0", "S1", "HDM"]
START_NODES = ["S0", "S1", "CXL"]
# (op token in the corner name, x-axis label suffix). rd_owned == owned read.
OPCOLS = [("S0_R", "S0"), ("S1_R", "S1"),
          ("CXL_R-nc", "CXL:nc"), ("CXL_R-shared", "CXL:shared"),
          ("CXL_R-owned", "CXL:rd_owned")]
# ── socket display remap (LABELS ONLY; data tokens stay S0/S1) ────────────────
# HOMES / START_NODES / OPCOLS above are DATA (matched against corner strings and
# used as MODEL keys) and must stay S0/S1. Only text drawn into the chart is
# remapped: S0 = remote socket (RS), S1 = local socket (LS); CXL/HDM pass through.
_SOCK_DISP = {"S0": "RS", "S1": "LS"}


def disp_node(tok):
    """One display token (S0->RS, S1->LS); CXL/HDM/'CXL:hint' pass through."""
    return _SOCK_DISP.get(tok, tok)


GROUP_GAP = 2.0
BAR_W = 0.85

# residual band (gap between the predicted stack and the measured median)
OVER_COLOR = "#111111"   # pred > meas: hollow x-hatch overlay (phantom over-count)
UNDER_COLOR = "#d62728"  # meas > pred: solid red cap (unexplained extra latency)


def load_measured(run_dir):
    """corner -> measured median_ns from <run>/chart/chart_S_R.csv."""
    path = os.path.join(run_dir, "chart", "chart_S_R.csv")
    meas = {}
    with open(path, newline="") as fh:
        for row in csv.DictReader(fh):
            try:
                meas[row["corner"]] = float(row["median_ns"])
            except (KeyError, ValueError):
                continue
    return meas


def stacked_legs(corner):
    """Ordered (leg_key) list for a corner, bottom->top, or None if no model."""
    legs = MODEL.get(corner)
    if legs is None:
        return None
    return sorted(legs, key=lambda k: LEG[k]["order"])


def draw(meas, out_path, y_max=ybar.Y_MAX_NS):
    fig, ax = plt.subplots(figsize=(20, ybar.fig_height_in()))

    xpos, xlabels, centers = [], [], []
    x = 0.0
    ymax = 0.0
    used_legs = set()
    saw_outlier = saw_over = saw_under = False
    resid_rows = []

    for home in HOMES:
        block_xs = []
        for sn in START_NODES:
            for op_tok, op_lab in OPCOLS:
                corner = f"{home}.{sn}_S.{op_tok}"
                if corner not in MODEL:
                    continue
                xpos.append(x)
                block_xs.append(x)
                xlabels.append(f"{disp_node(sn)}→{disp_node(op_lab)}")
                m = meas.get(corner)
                legs = stacked_legs(corner)

                if legs is None:                       # open outlier — not decomposed
                    saw_outlier = True
                    h = m if m is not None else 0.0
                    ax.bar(x, h, width=BAR_W, color="0.80", edgecolor="black",
                           linewidth=0.5, hatch="...", zorder=2)
                    ymax = max(ymax, h)
                    ax.annotate(f"{m:.0f}\nopen" if m is not None else "open",
                                xy=(x, h), xytext=(0, 3), textcoords="offset points",
                                ha="center", va="bottom", fontsize=8.5,
                                color="0.25", fontweight="bold")
                    x += 1.0
                    continue

                bottom, pred = 0.0, 0.0
                for k in legs:
                    used_legs.add(k)
                    seg = LEG[k]["ns"]
                    ax.bar(x, seg, width=BAR_W, bottom=bottom,
                           color=LEG[k]["color"], edgecolor="black", linewidth=0.4,
                           hatch="//" if LEG[k]["tier2"] else None, zorder=2)
                    bottom += seg
                    pred += seg

                # reconcile the predicted stack to the measured median; the residual
                # is drawn as a band so the model error is visible per bar.
                if m is not None:
                    resid = m - pred
                    if resid >= 1:        # under-predict: solid red cap pred->meas
                        ax.bar(x, resid, width=BAR_W, bottom=pred, color=UNDER_COLOR,
                               edgecolor="black", linewidth=0.4, zorder=3)
                        saw_under = True
                    elif resid <= -1:     # over-predict: hollow x-hatch over meas->pred
                        ax.bar(x, -resid, width=BAR_W, bottom=m, facecolor="none",
                               edgecolor=OVER_COLOR, linewidth=1.1, hatch="xxx",
                               zorder=5)
                        saw_over = True
                    ax.hlines(m, x - BAR_W / 2, x + BAR_W / 2, color="black",
                              linewidth=1.0, zorder=6)
                    resid_rows.append((corner, pred, m, resid))
                ymax = max(ymax, pred, m or 0.0)

                top = max(pred, m or 0.0)
                # measured (bold) sits just above the bar; predicted (plain) goes
                # ABOVE it so it is never hidden behind the bar / residual cap.
                ax.annotate(f"{m:.0f}", xy=(x, top), xytext=(0, 2),
                            textcoords="offset points", ha="center", va="bottom",
                            fontsize=8.5, fontweight="bold", color="0.10")
                ax.annotate(f"{pred:.0f}", xy=(x, top), xytext=(0, 15),
                            textcoords="offset points", ha="center", va="bottom",
                            fontsize=7.0, color="0.45")
                x += 1.0
            x += 0.0
        centers.append((block_xs[0] + block_xs[-1]) / 2.0)
        x += GROUP_GAP

    ax.set_xticks(xpos)
    ax.set_xticklabels(xlabels, rotation=90, fontsize=6, family="monospace")
    for home, cx in zip(HOMES, centers):
        ax.annotate(f"home={disp_node(home)}", xy=(cx, 0), xycoords=("data", "axes fraction"),
                    xytext=(0, -42), textcoords="offset points", ha="center",
                    va="top", fontsize=11, fontweight="bold")

    if y_max is None:   # --ymax auto: headroom for the pred-over-measured labels
        ax.set_ylim(0, ymax * 1.13)
    ax.margins(x=0.01)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("latency (ns) — stack = predicted legs;  red cap / black ✕ = model residual")
    ax.set_title("Latency breakdown — test  *.*_S.*_R   (45 corners)\n"
                 "each bar = symbolic sum of legs (latency_breakdown.md §10); "
                 "CXL→* bars are device reads on the FPGA clock", fontsize=13)

    # legend: legs in stack order, then the markers
    handles = [Patch(facecolor=LEG[k]["color"], edgecolor="black",
                     hatch="//" if LEG[k]["tier2"] else None, label=leg_label(k))
               for k in sorted(used_legs, key=lambda k: (LEG[k]["order"], k))]
    handles.append(Patch(facecolor="white", edgecolor="black",
                         label="| black tick = measured median"))
    if saw_under:
        handles.append(Patch(facecolor=UNDER_COLOR, edgecolor="black",
                             label="measured > predicted: unexplained (meas − pred)"))
    if saw_over:
        handles.append(Patch(facecolor="none", edgecolor=OVER_COLOR, hatch="xxx",
                             label="predicted > measured: over-count (pred − meas)"))
    if saw_outlier:
        handles.append(Patch(facecolor="0.80", edgecolor="black", hatch="...",
                             label="open: S→owned self-upgrade, not decomposed"))
    ax.legend(handles=handles, fontsize=8.5, ncol=1, loc="upper left",
              bbox_to_anchor=(1.005, 1.0), framealpha=0.95,
              title="latency legs (bottom→top)\n(// = Tier-2 inferred offset)",
              title_fontsize=9)

    # fixed y scale + fixed axes-box height (do NOT tight_layout after this).
    # Wider right pad than the default: the leg legend sits outside the axes.
    ybar.apply(fig, ax, y_max=y_max, pad_right=3.9, data_max=ymax,
               what=os.path.basename(out_path))
    fig.savefig(out_path, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)
    return resid_rows


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="cacheline_state_lat_<timestamp> run directory")
    ap.add_argument("--out", default=None,
                    help="output dir for the PNG (default: log/s_read_breakdown)")
    ybar.add_ymax_arg(ap)
    args = ap.parse_args(argv)
    y_max = ybar.parse_ymax(ap, args.ymax)

    run_dir = os.path.abspath(args.run_dir)
    meas = load_measured(run_dir)

    out_dir = args.out or os.path.join(os.getcwd(), "log", "s_read_breakdown")
    os.makedirs(out_dir, exist_ok=True)
    out_path = os.path.join(out_dir, "bar_S_R_breakdown.png")

    resid = draw(meas, out_path, y_max=y_max)
    print(f"wrote {out_path}")

    # residual self-check — should reproduce the doc's pred/meas/resid columns
    worst = max((abs(r[3]) for r in resid), default=0.0)
    print(f"\n{'corner':<26}{'pred':>6}{'meas':>6}{'resid':>7}")
    for corner, pred, m, d in resid:
        print(f"{corner:<26}{pred:>6.0f}{m:>6.0f}{d:>+7.0f}")
    print(f"\nmodeled corners: {len(resid)}   worst |resid| = {worst:.0f} ns")


if __name__ == "__main__":
    main()
