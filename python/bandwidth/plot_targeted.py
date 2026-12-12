#!/usr/bin/env python3
"""plot_targeted - figures for the targeted-pressure corner groups.

File:        python/bandwidth/plot_targeted.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    plot_bw.py draws the SIZE LADDERS (bandwidth vs working set).  The corners
    added for doc/specs/2026-08-08-bw-targeted-pressure-replan.md are not
    ladders - each is one fixed-window point on a SOURCE axis - so they need
    their own figures, and plot_bw.py silently skips them ("no device data").

    Four figures, one per question the replan actually asks:

      bw_src_lever.png          rate vs k for A2 (holder cores) and A8 (sharers).
                                THE lever: if capacity moves with k, the holder
                                core is the limiter; if it is flat, it is not.
      bw_src_corners.png        every source corner against the cold-DRAM
                                baseline, per ruler, with the iMC CAS witness
                                printed on each bar.
      bw_write_fanout.png       write rate vs sharer count (does invalidating k
                                copies cost throughput?).
      bw_initial_vs_steady.png  for corners the stream consumes, the initial
                                state vs what the stream converged to.

    RUN AS NON-ROOT.  matplotlib is a --user install here, so a sudo-launched
    plot step dies with ModuleNotFoundError.

    Chart conventions, matched to plot_bw.py so the whole result set reads as
    one system: colour carries the RULER (the entity) in fixed order and is
    never cycled; the baseline is a muted reference line, never a series hue;
    values are labelled directly in ink rather than tinted; one y-axis per
    figure; grid and spines recessive.  These are static PNGs for the log and
    the paper, so there is no hover layer and no dark variant.

Usage:
    python3 python/bandwidth/plot_targeted.py --csv log/<run>/bw.csv \
        --out-dir log/<run>/plots
"""
from __future__ import annotations

import argparse
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt            # noqa: E402
from matplotlib.lines import Line2D        # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analyze_targeted import load, find, find_k     # noqa: E402

# Same slots, same order, as plot_bw.py - the validated categorical palette.
C_BLUE, C_ORANGE, C_AQUA = "#2a78d6", "#eb6834", "#1baf7a"
INK, INK_SOFT, GRID = "#0b0b0b", "#52514e", "#d8d7d2"

# Colour follows the RULER, which is the entity being compared. Fixed
# assignment: a figure that happens to omit `shared` must not repaint `nc`.
RULER_COLOR = {"nc": C_BLUE, "shared": C_ORANGE, "owned": C_AQUA}
RULER_LABEL = {
    "nc": "nc (RdCurr) — 400 Mops/s ruler",
    "shared": "shared (RdShared) — 127 Mops/s ruler",
    "owned": "owned (RdOwnNoData)",
}


def style(ax, ylabel, title):
    ax.set_ylabel(ylabel, fontsize=10, color=INK)
    ax.set_title(title, fontsize=12, color=INK, pad=12)
    ax.grid(True, axis="y", color=GRID, linewidth=0.8, alpha=0.9)
    ax.set_axisbelow(True)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=INK_SOFT, labelsize=9)


def baseline_line(ax, val, label):
    """The cold-DRAM baseline is a REFERENCE, not a series, so it gets muted
    ink and a dashed rule rather than a categorical hue."""
    if val is None:
        return None
    ax.axhline(val, color=INK_SOFT, linestyle=(0, (5, 3)), linewidth=1.4, zorder=1)
    # Left-anchored: the rightmost data point is always the largest k, and a
    # right-anchored label lands on top of its value annotation.
    ax.text(0.008, val, "%s %.0f" % (label, val), transform=ax.get_yaxis_transform(),
            ha="left", va="bottom", fontsize=8, color=INK_SOFT)
    return Line2D([0], [0], color=INK_SOFT, linestyle=(0, (5, 3)), linewidth=1.4,
                  label="%s (%.0f Mops/s)" % (label, val))


def fig_lever(head, out_dir):
    """A2 (holder cores) and A8 (sharers): does the rate move with k?"""
    fams = [("A2", "_k%d.", "A2 — k holder cores, disjoint 1 KiB blocks\n"
                             "(working set fixed at 1 MiB: only k changes)"),
            ("A8", ".S%d.", "A8 — k sharers, every core holds every line\n"
                            "(reopened by the v2 audit)")]
    have = False
    fig, axes = plt.subplots(1, 2, figsize=(12.2, 5.0))
    for ax, (corner, marker, title) in zip(axes, fams):
        handles = []
        for hint in ("nc", "shared"):
            xs, ys = [], []
            # k=1 for A2 is corner A1: one holder core is the same experiment.
            if corner == "A2":
                a1 = find(head, "A1", hint)
                if a1:
                    xs.append(1); ys.append(a1.mops)
            for k in (2, 4, 8):
                r = find_k(head, corner, k, hint, marker=marker)
                if r:
                    xs.append(k); ys.append(r.mops)
            if len(xs) < 2:
                continue
            have = True
            ax.plot(xs, ys, color=RULER_COLOR[hint], marker="o", linewidth=2.0,
                    markersize=8, markeredgecolor="white", markeredgewidth=1.2,
                    zorder=3)
            handles.append(Line2D([0], [0], color=RULER_COLOR[hint], marker="o",
                                  linewidth=2.0, markersize=8,
                                  label=RULER_LABEL[hint]))
            for x, y in zip(xs, ys):
                ax.annotate("%.0f" % y, (x, y), textcoords="offset points",
                            xytext=(0, 9), ha="center", fontsize=8, color=INK)
            b = find(head, "B", hint)
            if b:
                h = baseline_line(ax, b.mops, "cold DRAM")
                if h and hint == "nc":
                    handles.append(h)
        if not handles:
            # An empty matplotlib axes still draws a 0.0-1.0 scale, which reads
            # as "the rate collapsed" rather than "this corner has no data".
            ax.set_axis_off()
            ax.text(0.5, 0.5, "%s\n\nnot enough points\n(needs >= 2 of k = 2/4/8)"
                    % title.split("\n")[0], ha="center", va="center",
                    fontsize=10, color=INK_SOFT, transform=ax.transAxes)
            continue
        ax.set_xscale("log", base=2)
        ax.set_xticks([1, 2, 4, 8])
        ax.set_xticklabels(["1", "2", "4", "8"])
        ax.set_xlabel("k (cores)", fontsize=10, color=INK)
        style(ax, "device rate (Mops/s, hardware frame)", title)
        ax.legend(handles=handles, fontsize=8, frameon=False, loc="lower right")
    if not have:
        plt.close(fig)
        print("[plot_targeted] no A2/A8 rows -> skipping bw_src_lever.png")
        return
    fig.suptitle("The forward-capacity lever: does device read throughput follow "
                 "the number of host cores holding the line?",
                 fontsize=12.5, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.94))
    p = os.path.join(out_dir, "bw_src_lever.png")
    fig.savefig(p, dpi=150, facecolor="white")
    plt.close(fig)
    print("[plot_targeted] wrote %s" % p)


CORNERS = [
    ("B",  "cold DRAM (baseline)"),
    ("A1", "1 core, M"),
    ("A2", "k=8 cores, M"),
    ("A3", "1 core, E/clean"),
    ("A4", "LLC-M, no core copy"),
    ("A5", "remote (S0) core, M"),
    ("A8", "8 sharers, S"),
]


def fig_corners(head, out_dir):
    """Every source corner against the baseline, with its location witness."""
    rows = []
    for cid, label in CORNERS:
        for hint in ("nc", "shared"):
            r = (find_k(head, cid, 8, hint, marker="_k%d." if cid == "A2" else ".S%d.")
                 if cid in ("A2", "A8") else find(head, cid, hint))
            if r:
                rows.append((cid, label, hint, r))
    if not rows:
        print("[plot_targeted] no source-corner rows -> skipping bw_src_corners.png")
        return

    labels = []
    for cid, label in CORNERS:
        if any(r[0] == cid for r in rows):
            labels.append((cid, label))

    fig, ax = plt.subplots(figsize=(11.0, 0.46 * len(labels) * 2 + 2.6))
    h = 0.42
    yticks, yticklabels = [], []
    for i, (cid, label) in enumerate(labels):
        for j, hint in enumerate(("nc", "shared")):
            r = next((x[3] for x in rows if x[0] == cid and x[2] == hint), None)
            if not r:
                continue
            y = i * 1.0 + (0.5 - j) * (h * 1.05)
            ax.barh(y, r.mops, height=h * 0.92, color=RULER_COLOR[hint],
                    zorder=3, edgecolor="white", linewidth=0.8)
            # The witness rides the bar: a rate without it is under-determined.
            wit = ("CAS %.2f/op" % r.cas_rd) if r.cas_rd is not None else "no witness"
            ax.text(r.mops + 4, y, "%.0f   %s" % (r.mops, wit),
                    va="center", ha="left", fontsize=8, color=INK)
        yticks.append(i * 1.0)
        yticklabels.append("%s\n%s" % (cid, label))
    ax.set_yticks(yticks)
    ax.set_yticklabels(yticklabels, fontsize=9, color=INK)
    ax.invert_yaxis()
    ax.set_xlabel("device rate (Mops/s, hardware frame)", fontsize=10, color=INK)
    ax.grid(True, axis="x", color=GRID, linewidth=0.8)
    ax.grid(False, axis="y")
    ax.set_axisbelow(True)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=INK_SOFT, labelsize=9)
    ax.set_xlim(0, max(r[3].mops for r in rows) * 1.34)
    ax.set_title("Device read throughput by SOURCE — where the line lived when the "
                 "device asked for it\n"
                 "CAS/op is the location witness: ~1.0 = the op reached DRAM, "
                 "~0.0 = it never left the chip",
                 fontsize=12, color=INK, pad=14)
    present = [h_ for h_ in ("nc", "shared") if any(x[2] == h_ for x in rows)]
    ax.legend(handles=[Line2D([0], [0], color=RULER_COLOR[h_], linewidth=8,
                              label=RULER_LABEL[h_]) for h_ in present],
              fontsize=8.5, frameon=False, loc="lower right")
    fig.tight_layout()
    p = os.path.join(out_dir, "bw_src_corners.png")
    fig.savefig(p, dpi=150, facecolor="white")
    plt.close(fig)
    print("[plot_targeted] wrote %s" % p)


def fig_write_fanout(head, out_dir):
    fig, ax = plt.subplots(figsize=(7.6, 5.0))
    handles, have = [], False
    for hint in ("nc", "owned"):
        xs, ys = [], []
        w1 = find(head, "W1", hint)
        if w1:
            xs.append(1); ys.append(w1.mops)
        for k in (2, 4, 8):
            r = find_k(head, "W2", k, hint)
            if r:
                xs.append(k); ys.append(r.mops)
        if len(xs) < 2:
            continue
        have = True
        ax.plot(xs, ys, color=RULER_COLOR[hint], marker="o", linewidth=2.0,
                markersize=8, markeredgecolor="white", markeredgewidth=1.2, zorder=3)
        handles.append(Line2D([0], [0], color=RULER_COLOR[hint], marker="o",
                              linewidth=2.0, markersize=8, label=RULER_LABEL[hint]))
        for x, y in zip(xs, ys):
            ax.annotate("%.0f" % y, (x, y), textcoords="offset points",
                        xytext=(0, 9), ha="center", fontsize=8, color=INK)
    if not have:
        plt.close(fig)
        print("[plot_targeted] no write fan-out rows -> skipping bw_write_fanout.png")
        return
    bw = find(head, "BW", "nc")
    h = baseline_line(ax, bw.mops if bw else None, "cold invalidate")
    if h:
        handles.append(h)
    ax.set_xscale("log", base=2)
    ax.set_xticks([1, 2, 4, 8])
    ax.set_xticklabels(["1", "2", "4", "8"])
    ax.set_xlabel("host copies invalidated per op", fontsize=10, color=INK)
    style(ax, "device rate (Mops/s, hardware frame)",
          "Write fan-out — does invalidating k host copies cost throughput?")
    ax.legend(handles=handles, fontsize=8, frameon=False, loc="lower left")
    fig.tight_layout()
    p = os.path.join(out_dir, "bw_write_fanout.png")
    fig.savefig(p, dpi=150, facecolor="white")
    plt.close(fig)
    print("[plot_targeted] wrote %s" % p)


def fig_initial_vs_steady(head, out_dir):
    pairs = []
    for name, r in head.items():
        if r.measures != "initial" or not r.ok:
            continue
        stem = name.split(".", 1)[1]
        base = r.corner[:-1]
        s = next((v for n, v in head.items()
                  if v.ok and v.measures == "steady" and v.corner == base
                  and n.split(".", 1)[1] == stem), None)
        if s:
            pairs.append(("%s %s" % (base, r.hint), r.mops, s.mops))
    if not pairs:
        print("[plot_targeted] no initial/steady pairs -> skipping")
        return
    pairs.sort()
    fig, ax = plt.subplots(figsize=(max(7.0, 1.5 * len(pairs) + 3), 5.0))
    xs = range(len(pairs))
    w = 0.36
    ax.bar([x - w / 2 for x in xs], [p[1] for p in pairs], width=w,
           color=C_BLUE, zorder=3, edgecolor="white", linewidth=0.8)
    ax.bar([x + w / 2 for x in xs], [p[2] for p in pairs], width=w,
           color=C_ORANGE, zorder=3, edgecolor="white", linewidth=0.8)
    for x, (_, i, s) in zip(xs, pairs):
        ax.annotate("%.0f" % i, (x - w / 2, i), textcoords="offset points",
                    xytext=(0, 4), ha="center", fontsize=8, color=INK)
        ax.annotate("%.0f" % s, (x + w / 2, s), textcoords="offset points",
                    xytext=(0, 4), ha="center", fontsize=8, color=INK)
    ax.set_xticks(list(xs))
    ax.set_xticklabels([p[0] for p in pairs], fontsize=9, color=INK)
    style(ax, "device rate (Mops/s, hardware frame)",
          "Initial state vs steady state\n"
          "the steady bar is what the stream converged to, NOT the corner it is named for")
    ax.legend(handles=[Line2D([0], [0], color=C_BLUE, linewidth=8,
                              label="initial state (--repeat-with-setup)"),
                       Line2D([0], [0], color=C_ORANGE, linewidth=8,
                              label="steady state (plain stream)")],
              fontsize=8.5, frameon=False, loc="upper right")
    fig.tight_layout()
    p = os.path.join(out_dir, "bw_initial_vs_steady.png")
    fig.savefig(p, dpi=150, facecolor="white")
    plt.close(fig)
    print("[plot_targeted] wrote %s" % p)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args(argv)
    os.makedirs(args.out_dir, exist_ok=True)
    head = load(args.csv)
    if not head:
        print("[plot_targeted] no rows in %s" % args.csv)
        return 1
    fig_lever(head, args.out_dir)
    fig_corners(head, args.out_dir)
    fig_write_fanout(head, args.out_dir)
    fig_initial_vs_steady(head, args.out_dir)
    return 0


if __name__ == "__main__":
    sys.exit(main())
