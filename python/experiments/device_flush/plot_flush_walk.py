#!/usr/bin/env python3
"""Figures for the bulk device-flush (FH / FD) occupancy walks.

What the run measures
---------------------
`flush_walk_probe` seeds N lines into one DCOH cache partition in one device
state, then issues a TIMED bulk flush of that partition (FH = the host-memory
cache, FD = the HDM cache) and, immediately after, a second one whose latency is
the empty-walk floor.  So each cell is a point on a latency-vs-occupancy ladder,
in the FPGA (400 MHz) frame - no host T_floor, no T_req, never comparable to a
TSC-frame number except as a corner-vs-corner delta.

What the three figures say
--------------------------
  bar_flush_walk_<op>.png   the ladder as bars, grouped by N.  Drawn on the
                            repo-wide FIXED y scale (latency_bar_scale.py) so a
                            bar here is exactly as tall as the same latency in
                            bar_CXL_F.png - the single-line flush chart this
                            walk has to be compared against.
  line_flush_walk_<op>.png  THE physics figure.  Latency vs N with a
                            least-squares slope per (home, state) series, in
                            ns/line.  The slope is the verdict:
                              ~410 ns/line -> the walk evicts SERIALLY, one full
                                              host round trip per line;
                              ~310 ns/line -> the flush path is the capacity-
                                              eviction path (todolist Arm-D);
                              10-30 ns/line -> the walk PIPELINES, per-line RTT
                                              is hidden.
                            The two dashed reference lines are those anchors.
  bar_flush_cross.png       the cross-partition negative controls.  Per IP UG
                            p18-19, FH and FD touch DISJOINT partitions, so
                            (home=HDM, op=FH) and (home=S1, op=FD) must sit on
                            the empty walk at every N.  If they do not, the
                            partition contract is broken and no slope in the run
                            can be trusted.

Same visual language as python/experiments/cacheline_latency/plot_flush_bars.py:
bar = median, whisker = p25-p75 IQR (never mean +- std - the FPGA-frame
distribution has the same heavy right tail), value label at the top cap, one
colour per seeded device state, RS/LS display labels over machine S0/S1 keys.

Usage:
    python3 plot_flush_walk.py <run_dir> [--out DIR] [--ymax NS|auto]
                               [--xscale linear|log]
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
from matplotlib.lines import Line2D
from matplotlib.patches import Patch
from matplotlib.ticker import FixedLocator, FuncFormatter

# the repo-wide fixed y scale (same ns -> same bar height in every chart).
# The shared plotting helpers live in python/lib/ because more than one
# investigation imports them; "..","..","lib" is the depth from
# python/experiments/<name>/.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import latency_bar_scale as ybar

HOMES = ["S0", "S1", "HDM"]
STATES = ["I", "S", "E", "M"]
STATE_FULL = {"I": "Invalid (empty walk)", "S": "Shared",
              "E": "Exclusive", "M": "Modified"}
STATE_COLOR = {"I": "#7f7f7f", "S": "#1f77b4", "E": "#ff7f0e", "M": "#d62728"}

OP_FULL = {"FH": "Flush Entire DCOH Host Cache (awuser 0x5)",
           "FD": "Flush Entire DCOH Device Cache (awuser 0x6)"}
OP_PARTITION = {"FH": "host_cache", "FD": "hdm_cache"}
HOME_PARTITION = {"S0": "host_cache", "S1": "host_cache", "HDM": "hdm_cache"}

# socket display remap (LABELS ONLY): S0->RS (remote socket), S1->LS (local
# socket, the one the device attaches to). Data keys stay S0/S1.
_SOCK_DISP = {"S0": "RS", "S1": "LS"}

# per-home line style, so a (home, state) series is readable in mono too
HOME_LS = {"S0": "--", "S1": "-", "HDM": "-."}
HOME_MARK = {"S0": "s", "S1": "o", "HDM": "^"}

# The two settled anchors this walk is read against (both FPGA frame):
#   410 ns  single-line CleanEvictNoData round trip on a host-DRAM line
#           (device_rd_owned_s_upgrade.md §5, log/flush_sweep_20260721/)
#   310 ns  the exposed capacity-eviction term
#           (dcoh_allocation_rate_and_eviction.md)
REF_LINES = [(410.0, "single-line CleanEvictNoData RTT, host-DRAM"),
             (310.0, "capacity-eviction term")]

GROUP_GAP = 1.2
BAR_W = 0.86


def disp_home(tok):
    return _SOCK_DISP.get(tok, tok)


# ---------------------------------------------------------------------------
# data
# ---------------------------------------------------------------------------

def load_rows(run_dir):
    """Read the merged result.csv into a list of typed dicts.

    Cells with rc != 0 are dropped with a note: a failed cell's median is
    whatever the probe had when it gave up, and plotting it would draw a
    number that never happened."""
    path = run_dir if os.path.isfile(run_dir) else os.path.join(run_dir, "result.csv")
    if not os.path.isfile(path):
        return [], path
    out, bad = [], 0
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            try:
                if int(float(r.get("rc") or 0)) != 0:
                    bad += 1
                    continue
                row = {
                    "case": r.get("case", ""),
                    "home": r["home"].strip(),
                    "state": r["start_state"].strip(),
                    "op": r["op"].strip(),
                    "occ": int(float(r["occ_lines"])),
                    "p50": float(r["median_ns"]),
                    "p25": float(r["p25_ns"]),
                    "p75": float(r["p75_ns"]),
                }
            except (KeyError, ValueError):
                bad += 1
                continue
            try:
                row["empty"] = float(r["empty_median_ns"])
            except (KeyError, ValueError, TypeError):
                row["empty"] = None
            out.append(row)
    if bad:
        print("  note: skipped %d unusable/failed cell row(s)" % bad)
    return out, path


def native(rows, op):
    """Rows whose seeded lines live in the partition `op` actually walks."""
    return [r for r in rows if r["op"] == op
            and HOME_PARTITION.get(r["home"]) == OP_PARTITION[op]]


def cross(rows):
    """The cross-partition negative controls."""
    return [r for r in rows
            if HOME_PARTITION.get(r["home"]) != OP_PARTITION.get(r["op"])]


def order_key(row):
    h = HOMES.index(row["home"]) if row["home"] in HOMES else 9
    s = STATES.index(row["state"]) if row["state"] in STATES else 9
    return (h, s)


# ---------------------------------------------------------------------------
# shared drawing bits
# ---------------------------------------------------------------------------

def resolve_scale(y_max, data_max, what):
    """Pick the y scale actually used, and say so when it is not the fixed one.

    The fixed repo-wide scale is the whole point of latency_bar_scale.py, but a
    4096-line M walk can legitimately run past it. Clipping a bar silently is
    the one outcome worth avoiding, so overflow falls back to auto-scale and
    prints which scale the reader is looking at."""
    if y_max is None:
        print("  %s: AUTO y scale (per-figure), not the fixed %.0f ns scale"
              % (what, ybar.Y_MAX_NS))
        return None
    if data_max > y_max:
        print("NOTE: %s reaches %.0f ns, past the fixed repo-wide scale of "
              "%.0f ns.\n"
              "      Drawn with an AUTO per-figure y scale instead of clipping "
              "the bars, so\n"
              "      bar heights in this figure are NOT comparable to the other "
              "latency charts.\n"
              "      Pass --ymax %d to force one common scale across all of them."
              % (what, data_max, y_max, int(data_max + 200)), file=sys.stderr)
        return None
    print("  %s: fixed y scale 0..%.0f ns (comparable to every other latency "
          "chart)" % (what, y_max))
    return y_max


def draw_refs(ax, refs, span=None):
    """Dashed hline per reference, label outside the right spine.

    Labels are walked bottom-up and nudged apart so two close references do not
    overprint; only the TEXT moves, each line stays at its true value (same
    convention as plot_cacheline_state_bar.draw_refs)."""
    gap = span * 0.023 if span else 25.0
    last = None
    for y, label in sorted(refs, key=lambda kv: kv[0]):
        ax.axhline(y, ls="--", lw=0.9, color="0.45", alpha=0.85, zorder=0)
        ly = y
        if last is not None and ly - last < gap:
            ly = last + gap
        last = ly
        ax.annotate("%s  %.0f" % (label, y),
                    xy=(1.0, ly), xycoords=("axes fraction", "data"),
                    xytext=(5, 0), textcoords="offset points",
                    ha="left", va="center", fontsize=8.5, color="0.30",
                    annotation_clip=False)


def state_legend(ax, states, title="seeded device state"):
    ax.legend(handles=[Patch(facecolor=STATE_COLOR[s], edgecolor="black",
                             hatch="//", label="%s — %s" % (s, STATE_FULL[s]))
                       for s in STATES if s in states],
              title=title, fontsize=9, title_fontsize=9,
              loc="upper right", framealpha=0.95)


def save(fig, out_path):
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    fig.savefig(out_path, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)
    print("wrote %s" % out_path)


# ---------------------------------------------------------------------------
# (a) the ladder as bars
# ---------------------------------------------------------------------------

def fig_bars(rows, op, out_path, y_max):
    sel = native(rows, op)
    if not sel:
        print("  skip bar_flush_walk_%s.png: no %s rows in this run" % (op, op))
        return
    occs = sorted({r["occ"] for r in sel})
    homes = [h for h in HOMES if any(r["home"] == h for r in sel)]
    states = [s for s in STATES if any(r["state"] == s for r in sel)]
    multi_home = len(homes) > 1

    # The extra bottom pad must be in the FIGURE height as well as in apply()'s
    # subplots_adjust, or apply() takes it out of the axes box instead and the
    # bars come out ~9 % short per ns -- silently breaking the one thing the
    # shared scale exists to guarantee (same ns => same bar height everywhere).
    pad_bottom = ybar.PAD_BOTTOM_IN + (0.5 if multi_home else 0.0)
    fig, ax = plt.subplots(figsize=(max(11.0, 0.55 * len(sel) + 5.0),
                                    ybar.fig_height_in(pad_bottom=pad_bottom)))

    xticks, xlabels, centers, x, data_max = [], [], [], 0.0, 0.0
    for occ in occs:
        group = sorted([r for r in sel if r["occ"] == occ], key=order_key)
        xs = []
        for r in group:
            ax.bar(x, r["p50"], width=BAR_W, color=STATE_COLOR.get(r["state"], "0.5"),
                   edgecolor="black", linewidth=0.5, hatch="//",
                   yerr=[[max(0.0, r["p50"] - r["p25"])],
                         [max(0.0, r["p75"] - r["p50"])]],
                   error_kw=dict(ecolor="0.35", elinewidth=0.8, capsize=3, alpha=0.8))
            ax.annotate("%.0f" % r["p50"], xy=(x, r["p75"]), xytext=(0, 2),
                        textcoords="offset points", ha="center", va="bottom",
                        fontsize=10, color="0.15")
            lab = ("%s/%s" % (disp_home(r["home"]), r["state"])) if multi_home else r["state"]
            xticks.append(x)
            xlabels.append(lab)
            xs.append(x)
            data_max = max(data_max, r["p75"], r["p50"])
            x += 1.0
        centers.append(sum(xs) / len(xs) if xs else x)
        x += GROUP_GAP

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, fontsize=10, family="monospace",
                       rotation=90 if multi_home else 0)
    for occ, cx in zip(occs, centers):
        ax.annotate("N=%d" % occ, xy=(cx, 0), xycoords=("data", "axes fraction"),
                    xytext=(0, -28 if not multi_home else -52),
                    textcoords="offset points",
                    ha="center", va="top", fontsize=11, fontweight="bold")

    # the empty-walk floor measured in this very run (the second flush)
    empties = [r["empty"] for r in sel if r["empty"] is not None]
    refs = list(REF_LINES)
    if empties:
        refs.append((float(np.median(empties)), "empty-walk floor (2nd flush)"))

    # 1.32 rather than the usual 1.16: the tallest bars are on the right, which is
    # where the upper-right legend sits, and at 1.16 the legend lands on the value
    # labels of the deepest-occupancy group -- the numbers the figure exists for.
    used = resolve_scale(y_max, max(data_max, max(v for v, _ in refs)),
                         os.path.basename(out_path))
    if used is None:
        ax.set_ylim(0, max(data_max, max(v for v, _ in refs)) * 1.32 + 1.0)
    draw_refs(ax, refs, span=used or ax.get_ylim()[1])

    ax.margins(x=0.02)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR   ·   FPGA clock")
    ax.set_title("Bulk device flush  —  %s  —  latency vs resident lines\n"
                 "home = %s   (device/FPGA clock, no host T_floor)"
                 % (OP_FULL.get(op, op),
                    " · ".join(disp_home(h) for h in homes)))
    state_legend(ax, states)
    ybar.apply(fig, ax, y_max=used, data_max=data_max,
               pad_bottom=pad_bottom, what=os.path.basename(out_path))
    save(fig, out_path)


# ---------------------------------------------------------------------------
# (b) the physics figure: latency vs occupancy, with a per-series slope
# ---------------------------------------------------------------------------

def _thin_labels(ticks, logx):
    """Which tick values keep a printed label (linear x crowds the low end)."""
    if logx or len(ticks) < 2:
        return set(ticks)
    span = max(ticks) - min(ticks)
    if span <= 0:
        return set(ticks)
    keep, last = set(), None
    for t in sorted(ticks):
        if last is None or (t - last) >= 0.008 * span:
            keep.add(t)
            last = t
    keep.add(max(ticks))
    return keep


def fit_slope(xs, ys):
    """Least-squares (ns/line, intercept ns) over the occ>0 points.

    Returns (None, None) with fewer than two points. The intercept is returned
    and shown because the ladder is geometric (1, 64, ... 4096), so the top
    point dominates the fit: a walk that pipelines below the capacity edge and
    serializes above it still prints ONE slope, and the legend would then label
    that average as the verdict. Comparing the fitted intercept against the
    run's own measured empty-walk floor is the cheap tell -- they agree for a
    single-regime walk and diverge for a two-regime one.
    """
    if len(xs) < 2:
        return None, None
    slope, intercept = np.polyfit(np.asarray(xs, float), np.asarray(ys, float), 1)
    return float(slope), float(intercept)


def fig_lines(rows, op, out_path, y_max, xscale):
    sel = native(rows, op)
    if not sel:
        print("  skip line_flush_walk_%s.png: no %s rows in this run" % (op, op))
        return
    series = {}
    for r in sel:
        series.setdefault((r["home"], r["state"]), []).append(r)
    keys = sorted(series, key=lambda k: (HOMES.index(k[0]) if k[0] in HOMES else 9,
                                         STATES.index(k[1]) if k[1] in STATES else 9))

    fig, ax = plt.subplots(figsize=(13.0, ybar.fig_height_in()))
    all_n = sorted({r["occ"] for r in sel})
    logx = (xscale == "log")
    data_max, handles = 0.0, []

    for home, state in keys:
        pts = sorted(series[(home, state)], key=lambda r: r["occ"])
        pos = [r for r in pts if r["occ"] > 0]
        color = STATE_COLOR.get(state, "0.5")
        data_max = max([data_max] + [r["p75"] for r in pts])

        if not pos:
            # a state that only exists at N=0 (the I / empty-walk cell)
            y = float(np.median([r["p50"] for r in pts]))
            if logx:
                ax.axhline(y, ls=":", lw=1.2, color=color, alpha=0.9)
            else:
                ax.plot([0], [y], marker=HOME_MARK.get(home, "o"), ms=7,
                        color=color, ls="none")
            handles.append(Line2D([], [], color=color, marker=HOME_MARK.get(home, "o"),
                                  ls=":" if logx else "none",
                                  label="%s · %s  (N=0 floor %.0f ns)"
                                        % (disp_home(home), state, y)))
            continue

        xs = [r["occ"] for r in pos]
        y50 = [r["p50"] for r in pos]
        ax.fill_between(xs, [r["p25"] for r in pos], [r["p75"] for r in pos],
                        color=color, alpha=0.15, linewidth=0)
        ax.plot(xs, y50, ls=HOME_LS.get(home, "-"), lw=1.6, color=color,
                marker=HOME_MARK.get(home, "o"), ms=5.5)
        slope, intercept = fit_slope(xs, y50)
        lab = "%s · %s" % (disp_home(home), state)
        if slope is not None:
            lab += "   slope = %.1f ns/line" % slope
            floor = next((r["empty"] for r in pos if r.get("empty")), None)
            if floor:
                lab += " (fit b=%.0f vs floor %.0f)" % (intercept, floor)
            else:
                lab += " (fit b=%.0f)" % intercept
        handles.append(Line2D([], [], color=color, lw=1.6,
                              ls=HOME_LS.get(home, "-"),
                              marker=HOME_MARK.get(home, "o"), ms=5.5, label=lab))

    if logx:
        ax.set_xscale("log")
        ticks = [n for n in all_n if n > 0]
    else:
        ticks = all_n
    if ticks:
        ax.xaxis.set_major_locator(FixedLocator(ticks))
        ax.xaxis.set_minor_locator(FixedLocator([]))
        # On a linear axis the low ladder steps (0, 1, 64) sit on top of each
        # other, so their LABELS are thinned - the tick, the marker and the
        # ladder list in the axis label all keep the real N visible.
        keep = _thin_labels(ticks, logx)
        ax.xaxis.set_major_formatter(
            FuncFormatter(lambda v, _: "%d" % v if round(v) in keep else ""))
        ax.tick_params(axis="x", labelrotation=45)
        for lbl in ax.get_xticklabels():
            lbl.set_horizontalalignment("right")
    ax.set_xlabel("resident lines seeded before the timed flush   (%s x)\n"
                  "N ∈ {%s}"
                  % ("log" if logx else "linear",
                     ", ".join(str(n) for n in all_n)))

    used = resolve_scale(y_max, max(data_max, max(v for v, _ in REF_LINES)),
                         os.path.basename(out_path))
    if used is None:
        ax.set_ylim(0, max(data_max, max(v for v, _ in REF_LINES)) * 1.16 + 1.0)
    draw_refs(ax, REF_LINES, span=used or ax.get_ylim()[1])

    ax.grid(True, axis="y", alpha=0.25)
    ax.grid(True, axis="x", alpha=0.12)
    ax.margins(x=0.02)
    ax.set_ylabel("median latency (ns)   ·   band = p25–p75 IQR   ·   FPGA clock")
    ax.set_title("Bulk device flush  —  %s  —  serial or pipelined?\n"
                 "slope is the per-line eviction cost; intercept is the walk "
                 "floor   (device/FPGA clock)" % OP_FULL.get(op, op))
    ax.legend(handles=handles, title="home · seeded device state",
              fontsize=9, title_fontsize=9, loc="upper left", framealpha=0.95)
    ybar.apply(fig, ax, y_max=used, data_max=data_max,
               what=os.path.basename(out_path))
    save(fig, out_path)


# ---------------------------------------------------------------------------
# (c) the cross-partition negative controls
# ---------------------------------------------------------------------------

def fig_cross(rows, out_path, y_max):
    sel = cross(rows)
    if not sel:
        print("  skip bar_flush_cross.png: no cross-partition control rows "
              "(run hdm:FH and s1:FD to get them)")
        return
    groups = sorted({(r["home"], r["op"]) for r in sel},
                    key=lambda k: (HOMES.index(k[0]) if k[0] in HOMES else 9, k[1]))

    fig, ax = plt.subplots(figsize=(11.0, ybar.fig_height_in()))
    xticks, xlabels, centers, x, data_max = [], [], [], 0.0, 0.0
    states_seen = set()
    for home, op in groups:
        grp = [r for r in sel if r["home"] == home and r["op"] == op]
        xs = []

        # the floor this group has to match: the second (empty) flush of its own
        # cells, measured in the same window - not an anchor from another run.
        empties = [r["empty"] for r in grp if r["empty"] is not None]
        floor = None
        if empties:
            floor = float(np.median(empties))
            ax.bar(x, floor, width=BAR_W, color=STATE_COLOR["I"],
                   edgecolor="black", linewidth=0.5, hatch="//")
            ax.annotate("%.0f" % floor, xy=(x, floor), xytext=(0, 2),
                        textcoords="offset points", ha="center", va="bottom",
                        fontsize=10, color="0.15")
            ax.axhline(floor, xmin=0, xmax=1, ls=":", lw=0.9, color="0.55",
                       alpha=0.7, zorder=0)
            xticks.append(x); xlabels.append("empty"); xs.append(x)
            states_seen.add("I")
            data_max = max(data_max, floor)
            x += 1.0

        # one bar per state at its largest measured occupancy: if the partition
        # contract holds, every one of these equals the floor beside it
        for st in STATES:
            cand = [r for r in grp if r["state"] == st and r["occ"] > 0]
            if not cand:
                continue
            r = max(cand, key=lambda z: z["occ"])
            ax.bar(x, r["p50"], width=BAR_W, color=STATE_COLOR.get(st, "0.5"),
                   edgecolor="black", linewidth=0.5, hatch="//",
                   yerr=[[max(0.0, r["p50"] - r["p25"])],
                         [max(0.0, r["p75"] - r["p50"])]],
                   error_kw=dict(ecolor="0.35", elinewidth=0.8, capsize=3, alpha=0.8))
            # the delta is the verdict, and it stays readable even on the fixed
            # 1100 ns scale where a 10 ns deviation is one pixel of bar height
            txt = "%.0f" % r["p50"]
            if floor is not None:
                txt += "\nΔ%+.0f" % (r["p50"] - floor)
            ax.annotate(txt, xy=(x, r["p75"]), xytext=(0, 2),
                        textcoords="offset points", ha="center", va="bottom",
                        fontsize=10, color="0.15")
            xticks.append(x); xlabels.append("%s@%d" % (st, r["occ"])); xs.append(x)
            states_seen.add(st)
            data_max = max(data_max, r["p75"], r["p50"])
            x += 1.0

        centers.append(sum(xs) / len(xs) if xs else x)
        x += GROUP_GAP

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, fontsize=10, family="monospace")
    for (home, op), cx in zip(groups, centers):
        ax.annotate("%s lines resident\n%s issued" % (disp_home(home), op),
                    xy=(cx, 0), xycoords=("data", "axes fraction"),
                    xytext=(0, -28), textcoords="offset points",
                    ha="center", va="top", fontsize=11, fontweight="bold")

    # 1.45, not the usual 1.16: every bar in this figure sits at its group's
    # empty-walk floor by construction, so the bars are all the same height and
    # the upper-right legend lands exactly on the value labels of the last two.
    # Those labels carry the verdict (the delta), so they must stay readable.
    used = resolve_scale(y_max, data_max, os.path.basename(out_path))
    if used is None:
        ax.set_ylim(0, max(data_max * 1.45, 1.0))
    ax.margins(x=0.02)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR   ·   FPGA clock")
    ax.set_title("Cross-partition negative control  —  a bulk flush of the "
                 "OTHER cache\nmust cost exactly the empty walk   (IP UG p18–19: "
                 "FH and FD touch disjoint partitions)")
    ax.annotate("any bar above its `empty` neighbour breaks the partition "
                "contract\nand invalidates every FH/FD slope in this run",
                xy=(0.015, 0.97), xycoords="axes fraction", ha="left", va="top",
                fontsize=9, color="0.20",
                bbox=dict(boxstyle="round", fc="#fffbe6", ec="0.6", alpha=0.9))
    state_legend(ax, states_seen)
    ybar.apply(fig, ax, y_max=used, data_max=data_max,
               what=os.path.basename(out_path))
    save(fig, out_path)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="a flush_walk_sweep run dir (or its result.csv)")
    ap.add_argument("--out", default=None, help="output dir (default <run_dir>/plots)")
    ap.add_argument("--xscale", default="linear", choices=["linear", "log"],
                    help="x scale of the line figure. log still ticks the real N "
                         "values, but drops the N=0 cell (it becomes a dotted "
                         "floor line)")
    ybar.add_ymax_arg(ap)
    args = ap.parse_args(argv)
    y_max = ybar.parse_ymax(ap, args.ymax)

    run_dir = os.path.abspath(args.run_dir)
    rows, path = load_rows(run_dir)
    if not rows:
        print("no usable rows in %s — nothing to plot" % path)
        return 0
    base = os.path.dirname(path) if os.path.isfile(run_dir) else run_dir
    out_dir = os.path.abspath(args.out) if args.out else os.path.join(base, "plots")
    os.makedirs(out_dir, exist_ok=True)
    print("read %d cell rows from %s" % (len(rows), path))

    ops = [o for o in ("FH", "FD") if any(r["op"] == o for r in rows)]
    for op in ops:
        fig_bars(rows, op, os.path.join(out_dir, "bar_flush_walk_%s.png" % op), y_max)
        fig_lines(rows, op, os.path.join(out_dir, "line_flush_walk_%s.png" % op),
                  y_max, args.xscale)
    fig_cross(rows, os.path.join(out_dir, "bar_flush_cross.png"), y_max)
    print("plots written to %s" % out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
