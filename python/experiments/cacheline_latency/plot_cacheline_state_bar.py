#!/usr/bin/env python3
"""Bar chart of median latency per corner for a cacheline_state_lat sweep run.

Same grouping as plot_cacheline_state_pdf.py: a "test" fixes start_state and the
base operation and wildcards the three node axes:

    {*}.{*}_{start_state}.{*}_{operation}

For each of the 6 tests (start_state in {I, S/E, M} x op in {R, W}) this draws
one bar chart of that test's corners' median latency (ns), with a p25-p75 IQR
whisker per bar. Layout within a chart:

  * bars are split into subgroups by cacheline home (S0, S1, HDM), with a gap
    between subgroups;
  * within a home subgroup bars cluster by start_node (one hue family);
  * a bar's colour encodes its (start_node, op_node) pair -- hue = start_node
    (S0 blue / S1 green / CXL orange), shade = op_node.
  * device ops (op_node == CXL, FPGA-PLD-timed) are hatched and additionally
    FAN OUT by cache hint: the single CXL op_node becomes one bar per hint
    (reads: nc/shared/rd_owned; writes: nc/owned/nc_push/rd_owned -- the device
    R-owned/RdOwn corner is an ownership acquisition, so it is shown in BOTH the
    read and write groups; see plot_cacheline_state_pdf.collect_corners), each a
    distinct shade, labelled e.g. `S0->CXL:nc`. Host ops (TSC-timed) are the
    plain R/W columns.

It also writes:
  * one "very wide" combined chart joining all 6 tests in a single figure;
  * a dedicated device-hint comparison chart per test (`bar_devhint_<st>_<op>`)
    showing only op_node=CXL corners, coloured by hint, to isolate the hint
    effect on device latency.

Bars are the MEDIAN (robust to the rare multi-microsecond TSC outliers); the
whisker is the p25-p75 inter-quartile range (the median always lies inside it,
so the whisker brackets the bar top faithfully).

Every figure written here uses the FIXED y scale from latency_bar_scale.py
(0..1100 ns over a 5.6-inch axes box), so a given latency is exactly the same
bar height in every chart -- across tests and across runs. Pass `--ymax auto`
to auto-scale each figure to its own data instead (the old behaviour).

Usage:
    python3 plot_cacheline_state_bar.py <run_dir> [--out <plots_dir>] [--ymax NS]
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

# the repo-wide fixed y scale (same ns -> same bar height in every chart)
# The shared plotting/trace helpers live in python/lib/ because more than one
# investigation imports them. Same reason src/platform/ exists on the C side.
import os as _os, sys as _sys
_sys.path.insert(0, _os.path.join(_os.path.dirname(_os.path.abspath(__file__)),
                                  "..", "..", "lib"))

import latency_bar_scale as ybar

# reuse the corner parsing / grouping / hint order from the PDF plotter
from plot_cacheline_state_pdf import (
    collect_corners,
    slug,
    hint_key,
    disp_hint,
    START_STATES,
    OPS,
)

HOMES = ["S0", "S1", "HDM"]
START_NODES = ["S0", "S1", "CXL"]

# ── socket display remap (LABELS ONLY; data tokens stay S0/S1) ────────────────
# The list values / dict keys above are DATA (matched against m["start_node"] /
# m["home"] from the CSV) and must stay S0/S1. Only text drawn into the chart is
# remapped: S0 = remote socket (RS), S1 = local socket (LS); CXL/HDM pass through.
_SOCK_DISP = {"S0": "RS", "S1": "LS"}


def disp_node(tok):
    """One node token for display only (S0->RS, S1->LS); CXL/HDM unchanged."""
    return _SOCK_DISP.get(tok, tok)

GROUP_GAP = 2.0   # bar-width units of empty space between home subgroups
BAR_W = 0.85

# colour: hue family per start_node, shade (lightness) per op_node. Host op_nodes
# get one shade each; the CXL op_node's hint variants get distinct shades.
HUE = {"S0": "Blues", "S1": "Greens", "CXL": "Oranges"}
SHADE_HOST = {"S0": 0.88, "S1": 0.60}
SHADE_DEV = {"nc": 0.62, "shared": 0.48, "owned": 0.36, "nc_push": 0.24,
             "rd_owned": 0.14}

# fixed palette for the dedicated device-hint comparison figures
HINT_COLOR = {"nc": "#d62728", "shared": "#1f77b4",
              "owned": "#2ca02c", "nc_push": "#9467bd",
              "rd_owned": "#8c564b"}


def is_device(op_node):
    return op_node == "CXL"


def combo_color(start_node, op_node, dev_hint):
    shade = SHADE_DEV.get(dev_hint, 0.4) if op_node == "CXL" else SHADE_HOST.get(op_node, 0.6)
    return matplotlib.colormaps[HUE[start_node]](shade)


def op_label(op_node, dev_hint, op=None):
    """Column label for an op_node. Device (CXL) ops append the cache hint; when
    op == 'W' the hint is relabelled for display (nc -> nc_wr, owned -> wr) via
    disp_hint. Host ops are just the node name. Display only: S0->RS, S1->LS."""
    node = disp_node(op_node)
    return (f"{node}:{disp_hint(op, dev_hint)}"
            if (op_node == "CXL" and dev_hint) else node)


def homes_present(corners):
    return [h for h in HOMES if any(m["home"] == h for m, _ in corners)]


def start_nodes_present(corners):
    return [sn for sn in START_NODES if any(m["start_node"] == sn for m, _ in corners)]


def eff_op_cols(corners):
    """Effective op-node columns present in the data, ordered S0, S1, then the
    CXL hint variants in canonical hint order. Each entry is (op_node, dev_hint),
    dev_hint=None for host columns."""
    host = [(on, None) for on in ("S0", "S1")
            if any(m["op_node"] == on for m, _ in corners)]
    dev_hints = sorted({m["dev_hint"] for m, _ in corners
                        if m["op_node"] == "CXL" and m.get("dev_hint")}, key=hint_key)
    return host + [("CXL", h) for h in dev_hints]


def grid_layout(homes, snodes, opcols):
    """Return ([(home, sn, on, dh, x), ...], [group_center_x, ...])."""
    pos, centers = [], []
    x = 0.0
    for home in homes:
        xs = []
        for sn in snodes:
            for on, dh in opcols:
                pos.append((home, sn, on, dh, x))
                xs.append(x)
                x += 1.0
        centers.append((xs[0] + xs[-1]) / 2.0 if xs else x)
        x += GROUP_GAP
    return pos, centers


def _col_rank(on, dh):
    """Sort key for an op-node column: host nodes (S0, S1) first in node order,
    then device (CXL) hint variants in canonical hint order — matches
    eff_op_cols()."""
    if on == "CXL":
        return (1, hint_key(dh))
    return (0, START_NODES.index(on) if on in START_NODES else 99)


def legend_handles(corners):
    """One patch per distinct (start_node, op_node, hint, label) present. The
    label uses each corner's OWN op, so in the combined figure a read 'CXL:nc' and
    a write 'CXL:nc_wr' show as separate entries (same colour, different label)."""
    seen, entries = set(), []
    for m, _ in corners:
        sn, on, dh, op = m["start_node"], m["op_node"], m.get("dev_hint"), m["op"]
        label = f"{disp_node(sn)}→{op_label(on, dh, op)}"
        key = (sn, on, dh, label)
        if key in seen:
            continue
        seen.add(key)
        sn_idx = START_NODES.index(sn) if sn in START_NODES else 99
        entries.append(((sn_idx,) + _col_rank(on, dh) + (op,), sn, on, dh, label))
    entries.sort(key=lambda e: e[0])
    return [Patch(facecolor=combo_color(sn, on, dh), edgecolor="black",
                  hatch="//" if is_device(on) else None, label=label)
            for _, sn, on, dh, label in entries]


def draw_test(ax, corners, title, op, value_labels=True, value_fs=9.5):
    """Draw one test's corners on ax; return the max y (bar or whisker) reached.
    `op` is the test's operation (R/W); it feeds the device-hint display relabel
    for write columns (nc -> nc_wr, owned -> wr) via op_label."""
    lut = {(m["home"], m["start_node"], m["op_node"], m.get("dev_hint")): lat
           for m, lat in corners}
    homes = homes_present(corners)
    snodes = start_nodes_present(corners)
    opcols = eff_op_cols(corners)
    pos, centers = grid_layout(homes, snodes, opcols)

    xticks, xlabels, ymax = [], [], 0.0
    for home, sn, on, dh, x in pos:
        xticks.append(x)
        xlabels.append(f"{disp_node(sn)}→{op_label(on, dh, op)}")
        lat = lut.get((home, sn, on, dh))
        if lat is None:
            continue
        # bar = median, whisker = p25..p75 IQR (median is always inside the IQR,
        # so both caps are real percentiles and bracket the bar top faithfully).
        p25, p50, p75 = (float(v) for v in np.percentile(lat, [25, 50, 75]))
        ax.bar(x, p50, width=BAR_W, color=combo_color(sn, on, dh),
               edgecolor="black", linewidth=0.4,
               hatch="//" if is_device(on) else None,
               yerr=[[p50 - p25], [p75 - p50]],
               error_kw=dict(ecolor="0.35", elinewidth=0.7, capsize=2, alpha=0.7))
        ymax = max(ymax, p75)
        if value_labels:
            ax.annotate(f"{p50:.0f}", xy=(x, p75), xytext=(0, 2),
                        textcoords="offset points", ha="center", va="bottom",
                        fontsize=value_fs, rotation=0, color="0.15")

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, rotation=90, fontsize=5, family="monospace")
    for home, cx in zip(homes, centers):
        ax.annotate(f"home={disp_node(home)}", xy=(cx, 0),
                    xycoords=("data", "axes fraction"),
                    xytext=(0, -46), textcoords="offset points",
                    ha="center", va="top", fontsize=9, fontweight="bold")
    ax.set_title(title)
    ax.set_ylim(bottom=0)  # top set by caller so value labels always fit
    ax.margins(x=0.01)
    ax.grid(True, axis="y", alpha=0.25)
    return ymax


LEGEND_TITLE = ("start_node → op_node   (hatched = device op / FPGA clock; "
                "CXL fans out by hint; rest = host / TSC)")

# ── platform reference lines (measured by bin/latency_refs → references.csv) ──

# The rows we draw. This is a WHITELIST: bin/latency_refs also writes
# instrumentation-CALIBRATION rows (r_nop, r_l1_dep, r_l1_chase256,
# r_l1_chase1024) that are not platform latencies and must not be drawn as
# reference lines. r_l1_chase1024 = 1301 ns in particular used to force the read
# charts to a ~1430 ns y-axis while the write charts sat at ~1075 — the main
# reason a given latency was a different bar height in different charts.
# load_references() reports every skipped row on stdout, so a genuinely new
# platform reference is never dropped silently: just add it here.
REF_LABEL = {
    "r_l1":          "L1 hit",
    "r_l2":          "L2 hit",
    "r_llc":         "LLC hit",
    "r_dram_local":  "local DRAM",
    "r_dram_remote": "remote DRAM",
    "r_hdm":         "HDM (CXL.mem)",
    "w_hit":         "L1 store",
    "w_llc":         "LLC store",
    "w_dram_local":  "local RFO",
    "w_dram_remote": "remote RFO",
    "w_hdm":         "HDM store",
}


def load_references(run_dir):
    """Read <run_dir>/references.csv (written by bin/latency_refs via the sweep)
    into {op: [(ref_name, median_ns), ...]}. Returns {} when absent — reference
    lines are optional. Same-rig, same-bracket measurements, so they include the
    same instrumentation floor as the host (TSC) bars; they do NOT apply to the
    hatched FPGA-clock bars.

    Only rows named in REF_LABEL are kept; calibration rows are skipped and
    listed on stdout (see the REF_LABEL comment)."""
    path = os.path.join(run_dir, "references.csv")
    refs, skipped = {}, []
    if not os.path.isfile(path):
        return refs
    with open(path) as fh:
        for row in csv.DictReader(fh):
            try:
                name, med = row["ref"], float(row["median_ns"])
            except (KeyError, ValueError):
                continue
            if name not in REF_LABEL:
                skipped.append(name)
                continue
            refs.setdefault(row["op"], []).append((name, med))
    if skipped:
        print(f"  skipped {len(skipped)} non-platform reference row(s): "
              f"{', '.join(skipped)}  (calibration, not drawn — add to REF_LABEL "
              f"in plot_cacheline_state_bar.py if one belongs on the charts)")
    return refs


def draw_refs(ax, refs, op, span=None):
    """Dashed hline per reference for this op; label outside the right spine.
    Returns the max reference y so the caller can extend ylim.

    References closer together than about one label height would overprint each
    other (e.g. `L1 hit 22` and `L2 hit 25`, 3 ns apart), so labels are walked
    bottom-up and nudged up to keep that gap. Only the TEXT moves — each dashed
    line always stays at its true value. `span` is the y-axis full scale used to
    size the gap; None falls back to a fixed 25 ns."""
    gap = span * 0.023 if span else 25.0
    ymax, last_label_y = 0.0, None
    for name, med in sorted(refs.get(op, []), key=lambda kv: kv[1]):
        ax.axhline(med, ls="--", lw=0.9, color="0.45", alpha=0.85, zorder=0)
        label_y = med
        if last_label_y is not None and label_y - last_label_y < gap:
            label_y = last_label_y + gap
        last_label_y = label_y
        ax.annotate(f"{REF_LABEL.get(name, name)}  {med:.0f}",
                    xy=(1.0, label_y), xycoords=("axes fraction", "data"),
                    xytext=(5, 0), textcoords="offset points",
                    ha="left", va="center", fontsize=8.5, color="0.30",
                    annotation_clip=False)
        ymax = max(ymax, med)
    return ymax


def plot_individual(start_state, op, corners, out_path, refs=None, y_max=ybar.Y_MAX_NS):
    fig, ax = plt.subplots(figsize=(16, ybar.fig_height_in()))
    ymax = draw_test(ax, corners, "Median latency  —  test  *.*_{st}.*_{op}   "
                     "({n} corners)".format(st=slug(start_state), op=op,
                                            n=len(corners)), op)
    ymax = max(ymax, draw_refs(ax, refs or {}, op, span=y_max))
    if y_max is None:                       # --ymax auto: per-figure scale
        ax.set_ylim(0, max(ymax * 1.10, 1.0))
    ax.set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR")
    ax.legend(handles=legend_handles(corners), fontsize=7, ncol=5, loc="upper left",
              title=LEGEND_TITLE, title_fontsize=8, framealpha=0.92)
    # fixed y scale + fixed axes-box height (do NOT tight_layout after this)
    ybar.apply(fig, ax, y_max=y_max, data_max=ymax,
               what=f"bar_{slug(start_state)}_{op}")
    fig.savefig(out_path, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)


def plot_combined(groups, out_path, refs=None, y_max=ybar.Y_MAX_NS):
    tests = [(st, op) for st in START_STATES for op in OPS if groups[(st, op)]]
    n = len(tests)
    fig, axes = plt.subplots(
        1, n, sharey=True,
        figsize=(10.5 * n, ybar.fig_height_in(pad_top=ybar.PAD_TOP_COMBINED_IN)))
    if n == 1:
        axes = [axes]
    ymaxes = []
    for ax, (st, op) in zip(axes, tests):
        corners = groups[(st, op)]
        ymaxes.append(draw_test(
            ax, corners,
            "*.*_{st}.*_{op}  ({k})".format(st=slug(st), op=op, k=len(corners)),
            op, value_fs=7.0))
        # reference lines only on the last panel of each op would be cramped;
        # draw lines on every panel but label only the rightmost one.
        for name, med in (refs or {}).get(op, []):
            ax.axhline(med, ls="--", lw=0.8, color="0.45", alpha=0.7, zorder=0)
    if refs and tests:
        last_ax, (_, last_op) = axes[-1], tests[-1]
        draw_refs(last_ax, refs, last_op, span=y_max)
        ymaxes.append(max((m for vals in refs.values() for _, m in vals),
                          default=0.0))
    if y_max is None:                       # --ymax auto: scale to this figure
        axes[0].set_ylim(0, max(max(ymaxes) * 1.10, 1.0))
    axes[0].set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR")
    union = [c for st, op in tests for c in groups[(st, op)]]
    fig.legend(handles=legend_handles(union), ncol=9, fontsize=8,
               loc="upper center", bbox_to_anchor=(0.5, 0.99),
               title=LEGEND_TITLE, title_fontsize=9)
    fig.suptitle(f"Median latency per corner — all {len(tests)} tests joined "
                 "(shared y-axis; CXL op_node fanned out by cache hint)",
                 y=0.995, fontsize=14)
    # same axes-box height as the individual charts, so a bar here is exactly as
    # tall as the same bar there (do NOT tight_layout after this)
    ybar.apply(fig, list(axes), y_max=y_max,
               pad_top=ybar.PAD_TOP_COMBINED_IN, data_max=max(ymaxes),
               what="bar_all_corners")
    fig.savefig(out_path, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)


def plot_devhint(start_state, op, corners, out_path, y_max=ybar.Y_MAX_NS):
    """Dedicated device-hint comparison: only op_node=CXL corners, x grouped by
    home x start_node, bars coloured by hint. Isolates the hint's latency effect
    while keeping the home/start_node structure. Returns False (no file) when the
    (state, op) group has no device corners."""
    dev = [(m, lat) for m, lat in corners
           if m["op_node"] == "CXL" and m.get("dev_hint")]
    if not dev:
        return False
    homes = homes_present(dev)
    snodes = start_nodes_present(dev)
    hints = sorted({m["dev_hint"] for m, _ in dev}, key=hint_key)
    lut = {(m["home"], m["start_node"], m["dev_hint"]): lat for m, lat in dev}

    pos, centers, xticks, xlabels = [], [], [], []
    x = 0.0
    for home in homes:
        hxs = []
        for sn in snodes:
            cluster = []
            for h in hints:
                pos.append((home, sn, h, x))
                cluster.append(x)
                hxs.append(x)
                x += 1.0
            xticks.append(sum(cluster) / len(cluster))
            xlabels.append(f"{disp_node(sn)}→CXL")
            x += 0.6  # gap between start_node clusters
        centers.append(sum(hxs) / len(hxs) if hxs else x)
        x += GROUP_GAP

    fig, ax = plt.subplots(figsize=(max(11.0, 0.42 * len(pos) + 3.0),
                                    ybar.fig_height_in()))
    ymax = 0.0
    for home, sn, h, x in pos:
        lat = lut.get((home, sn, h))
        if lat is None:
            continue
        p25, p50, p75 = (float(v) for v in np.percentile(lat, [25, 50, 75]))
        ax.bar(x, p50, width=0.86, color=HINT_COLOR.get(h, "0.5"),
               edgecolor="black", linewidth=0.4, hatch="//",
               yerr=[[p50 - p25], [p75 - p50]],
               error_kw=dict(ecolor="0.35", elinewidth=0.7, capsize=2, alpha=0.7))
        ymax = max(ymax, p75)
        ax.annotate(f"{p50:.0f}", xy=(x, p75), xytext=(0, 2),
                    textcoords="offset points", ha="center", va="bottom",
                    fontsize=9, rotation=0, color="0.15")

    ax.set_xticks(xticks)
    ax.set_xticklabels(xlabels, rotation=90, fontsize=6, family="monospace")
    for home, cx in zip(homes, centers):
        ax.annotate(f"home={disp_node(home)}", xy=(cx, 0),
                    xycoords=("data", "axes fraction"),
                    xytext=(0, -30), textcoords="offset points",
                    ha="center", va="top", fontsize=9, fontweight="bold")
    if y_max is None:                       # --ymax auto: per-figure scale
        ax.set_ylim(0, max(ymax * 1.12, 1.0))
    ax.margins(x=0.01)
    ax.grid(True, axis="y", alpha=0.25)
    ax.set_ylabel("median latency (ns)   ·   whisker = p25–p75 IQR")
    ax.set_title("Device-op latency by cache hint  —  *.*_{st}.CXL_{op}  "
                 "({k} corners)".format(st=slug(start_state), op=op, k=len(dev)))
    handles = [Patch(facecolor=HINT_COLOR.get(h, "0.5"), edgecolor="black",
                     hatch="//", label=disp_hint(op, h)) for h in hints]
    ax.legend(handles=handles, title="device hint", fontsize=8, title_fontsize=8,
              loc="upper left", framealpha=0.92)
    ybar.apply(fig, ax, y_max=y_max, data_max=ymax,
               what=f"bar_devhint_{slug(start_state)}_{op}")
    fig.savefig(out_path, dpi=ybar.DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="cacheline_state_lat_<timestamp> run directory")
    ap.add_argument("--out", default=None,
                    help="output dir for PNGs (default: <run_dir>/plots)")
    ap.add_argument("--no-refs", action="store_true",
                    help="do not draw the platform reference lines "
                         "(references.csv), even when the file is present")
    ybar.add_ymax_arg(ap)
    args = ap.parse_args(argv)
    y_max = ybar.parse_ymax(ap, args.ymax)

    run_dir = os.path.abspath(args.run_dir)
    if not os.path.isdir(run_dir):
        ap.error(f"not a directory: {run_dir}")
    out_dir = args.out or os.path.join(run_dir, "plots")
    os.makedirs(out_dir, exist_ok=True)

    print(f"reading corners from {run_dir}")
    print("y scale: " + ("per-figure auto (bars NOT comparable across charts)"
                         if y_max is None else
                         f"fixed 0..{y_max:.0f} ns over a {ybar.AXES_H_IN} in axes "
                         f"box — same latency = same bar height in every chart"))
    groups = collect_corners(run_dir)
    refs = {} if args.no_refs else load_references(run_dir)
    if refs:
        print(f"reference lines from {os.path.join(run_dir, 'references.csv')}")
    elif args.no_refs:
        print("reference lines disabled (--no-refs)")

    made = 0
    for st in START_STATES:
        for op in OPS:
            corners = groups[(st, op)]
            if not corners:
                print(f"  no corners for *.*_{slug(st)}.*_{op}, skipping")
                continue
            out_path = os.path.join(out_dir, f"bar_{slug(st)}_{op}.png")
            plot_individual(st, op, corners, out_path, refs=refs, y_max=y_max)
            made += 1
            print(f"  wrote {out_path}  ({len(corners)} corners)")
            dev_path = os.path.join(out_dir, f"bar_devhint_{slug(st)}_{op}.png")
            if plot_devhint(st, op, corners, dev_path, y_max=y_max):
                print(f"  wrote {dev_path}  (device-hint comparison)")

    if made:
        combined = os.path.join(out_dir, "bar_all_corners.png")
        plot_combined(groups, combined, refs=refs, y_max=y_max)
        print(f"  wrote {combined}  (all tests joined)")

    print(f"\n{made} individual + 1 combined bar chart(s) written to {out_dir}")


if __name__ == "__main__":
    main()
