#!/usr/bin/env python3
"""plot_source_curves - figures for the source-located bandwidth curves.

File:        python/bandwidth/plot_source_curves.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    plot_bw.py draws the original size ladders and plot_targeted.py draws the
    fixed-window source corners.  The SRC.* families added for
    doc/specs/done/2026-08-08-bw-source-located-curves-plan.md are neither: each is a
    rate-vs-working-set CURVE for one named SOURCE structure, so the source is
    the panel and the working set is the axis.

    Two figures:

      bw_source_panels.png   one small-multiple panel per source (8), three
                             hint lines each, on a shared log x-axis and a
                             shared y-axis so panels are comparable by eye.
      bw_source_nc.png       THE money figure: every source's `nc` curve on one
                             axis.  `nc` is the informative ruler - RdCurr never
                             allocates in the DCOH, so no device-cache overlay
                             sits between the reader and the source path.

    Encoding rules, matched to plot_bw.py / plot_targeted.py so the whole
    result set reads as one system:

      colour        carries the ENTITY.  In the panels that is the hint (fixed
                    slots, never cycled); in the money figure it is the source.
      a dashed rule marks the structure capacity each row claims, so the reader
                    can see the knee land on it (or not).

    RUN AS NON-ROOT.  matplotlib is a --user install here, so a sudo-launched
    plot step dies with ModuleNotFoundError.

Usage:
    python3 python/bandwidth/plot_source_curves.py --csv log/<run>/bw.csv \
        --out-dir log/<run>/plots
"""
from __future__ import annotations

import argparse
import os
import sys

import matplotlib
matplotlib.use("Agg")                       # headless: no display on this host
import matplotlib.pyplot as plt             # noqa: E402
from matplotlib.lines import Line2D         # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import fmt_size                                   # noqa: E402
from analyze_source_curves import (load, analyse, COLD_CAS_WS_FLOOR,  # noqa: E402
                                   ROW_META, ROW_ORDER, HINTS, CLAMP_MOPS)

DPI = 150

# The same validated colourblind-safe slots plot_bw.py uses, in the same order.
C_BLUE, C_ORANGE, C_AQUA = "#2a78d6", "#eb6834", "#1baf7a"
C_YELLOW, C_MAGENTA, C_GREEN = "#eda100", "#e87ba4", "#008300"
C_VIOLET, C_RED = "#4a3aa7", "#e34948"
INK, INK_SOFT, GRID = "#0b0b0b", "#52514e", "#d8d7d2"

HINT_COLOR = {"nc": C_BLUE, "shared": C_ORANGE, "owned": C_AQUA}
HINT_LABEL = {"nc": "nc (RdCurr) — never allocates",
              "shared": "shared (RdShared) — allocates",
              "owned": "owned (RdOwn) — allocates"}

# Fixed source slots.  Fixed so that a figure which happens to omit one row
# does not repaint the others; the LS/RS pairs deliberately share a hue family
# ordering so the UPI comparison reads across the legend.
ROW_COLOR = {
    "s1_l2": C_BLUE,    "s1_llc": C_AQUA,    "s1_dram": C_GREEN,
    "s0_l2": C_VIOLET,  "s0_llc": C_MAGENTA, "s0_dram": C_YELLOW,
    "hmc":   C_ORANGE,  "hdm":    C_RED,
}
ROW_MARK = {
    "s1_l2": "o", "s1_llc": "s", "s1_dram": "^",
    "s0_l2": "o", "s0_llc": "s", "s0_dram": "^",
    "hmc":   "D", "hdm":    "P",
}
ROW_STYLE = {"s0_l2": (0, (5, 2)), "s0_llc": (0, (5, 2)), "s0_dram": (0, (5, 2))}


def style_axis(ax, xs, ylabel=None, title=None):
    ax.set_xscale("log", base=2)
    if xs:
        ax.set_xticks(xs)
        ax.set_xticklabels([fmt_size(x) for x in xs], fontsize=7, rotation=45)
    ax.grid(True, color=GRID, linewidth=0.7, alpha=0.9)
    ax.set_axisbelow(True)
    for s in ("top", "right"):
        ax.spines[s].set_visible(False)
    for s in ("left", "bottom"):
        ax.spines[s].set_color(GRID)
    ax.tick_params(colors=INK_SOFT, labelsize=8)
    if ylabel:
        ax.set_ylabel(ylabel, fontsize=9, color=INK)
    if title:
        ax.set_title(title, fontsize=10, color=INK, pad=8)


def tick_sizes(curves):
    """A sparse, readable subset of the union ladder for the x ticks."""
    ws = sorted({p.ws for c in curves.values() for p in c.pts})
    keep = [w for w in ws if (w & (w - 1)) == 0]      # powers of two only
    return keep or ws


def draw_series(ax, c, color, marker, linestyle="-", label=None, lw=1.8,
                pts=None):
    """One curve.  pts defaults to the steady-state headline (c.pts); the
    cold family passes its own repeat pts."""
    pts = [p for p in (pts if pts is not None else c.sorted_pts()) if p.ok]
    if not pts:
        return None
    xs = [p.ws for p in pts]
    ys = [p.mops for p in pts]
    ax.plot(xs, ys, color=color, linestyle=linestyle, linewidth=lw, zorder=3,
            solid_capstyle="round", marker=marker, markersize=5.5,
            markeredgecolor=color, markeredgewidth=1.3)
    if label:
        return Line2D([0], [0], color=color, marker=marker, linestyle=linestyle,
                      linewidth=lw, markersize=6, label=label)
    return None


def capacity_rule(ax, row):
    cap = ROW_META.get(row, {}).get("capacity")
    if not cap:
        return None
    ax.axvline(cap, color=INK_SOFT, linestyle=(0, (3, 3)), linewidth=1.1,
               zorder=1)
    ax.text(cap, 0.985, " %s" % fmt_size(cap), transform=ax.get_xaxis_transform(),
            ha="left", va="top", fontsize=7, color=INK_SOFT)
    return Line2D([0], [0], color=INK_SOFT, linestyle=(0, (3, 3)), linewidth=1.1,
                  label="declared capacity of the named structure")


def fig_panels(curves, path):
    rows = [r for r in ROW_ORDER
            if any(curves.get("SRC.%s.RD_%s" % (r, h.upper())) for h in HINTS)]
    if not rows:
        return False
    ncol = 4 if len(rows) > 4 else len(rows)
    nrow = (len(rows) + ncol - 1) // ncol
    fig, axes = plt.subplots(nrow, ncol, figsize=(4.2 * ncol, 3.5 * nrow),
                             squeeze=False, sharey=True)
    xs = tick_sizes(curves)
    ymax = 0.0
    for c in curves.values():
        for p in c.pts:
            if p.ok and p.mops and p.mops > ymax:
                ymax = p.mops
    ymax = 50.0 * (int(ymax / 50.0) + 1)

    handles, cap_handle = [], None
    for i, row in enumerate(rows):
        ax = axes[i // ncol][i % ncol]
        meta = ROW_META.get(row, {})
        for h in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, h.upper()))
            if not c or not c.pts:
                continue
            lh = draw_series(ax, c, HINT_COLOR[h], "o",
                             label=HINT_LABEL[h] if i == 0 else None)
            if lh:
                handles.append(lh)
        ch = capacity_rule(ax, row)
        cap_handle = cap_handle or ch
        # The DCOH allocation clamp is the reference the allocating hints are
        # read against; a muted rule, never a categorical hue.
        ax.axhline(CLAMP_MOPS, color=INK_SOFT, linestyle=(0, (1, 2)),
                   linewidth=1.0, zorder=1)
        style_axis(ax, xs,
                   ylabel="Mops/s (hardware frame)" if i % ncol == 0 else None,
                   title="%s\n%s" % (row, meta.get("struct", "")))
        ax.set_ylim(0, ymax)
        ax.set_xlabel("working set (walked window)", fontsize=8, color=INK_SOFT)
    for j in range(len(rows), nrow * ncol):
        axes[j // ncol][j % ncol].set_axis_off()

    handles.append(Line2D([0], [0], color=INK_SOFT, linestyle=(0, (1, 2)),
                          linewidth=1.0,
                          label="DCOH allocation clamp (%.0f Mops/s)" % CLAMP_MOPS))
    if cap_handle:
        handles.append(cap_handle)
    fig.legend(handles=handles, loc="lower center", ncol=3, frameon=False,
               fontsize=8, bbox_to_anchor=(0.5, -0.02))
    fig.suptitle("Device read bandwidth by SOURCE of the line\n"
                 "each panel places the working set in one named structure, "
                 "then sweeps its size",
                 fontsize=12, color=INK)
    fig.tight_layout(rect=(0, 0.04, 1, 0.94))
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def _plateau_spread(curves, hint, floor=512 * 1024):
    """(min, max, n) rate over the points at or above @floor.

    Above 512 KiB the small-window per-task ramp is finished, so every row is
    on its own plateau (nc) or its own clamp (allocating hints) and a min/max
    over all of them is the honest "do the sources differ" number.
    """
    vals = []
    for row in ROW_ORDER:
        c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
        if not c:
            continue
        vals += [p.mops for p in c.pts
                 if p.ok and p.ws >= floor and p.mops]
    return (min(vals), max(vals), len(vals)) if len(vals) >= 2 else None


def fig_money(curves, path, hint="nc"):
    """Every source's curve for one hint, on one axis."""
    fig, ax = plt.subplots(figsize=(11.0, 6.0))
    xs = tick_sizes(curves)
    handles, drawn = [], 0
    for row in ROW_ORDER:
        c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
        if not c or not c.pts:
            continue
        meta = ROW_META.get(row, {})
        lh = draw_series(ax, c, ROW_COLOR[row], ROW_MARK[row],
                         linestyle=ROW_STYLE.get(row, "-"),
                         label="%s — %s" % (row, meta.get("struct", "")))
        if lh:
            handles.append(lh)
        drawn += 1
    if not drawn:
        plt.close(fig)
        return False
    ax.axhline(CLAMP_MOPS, color=INK_SOFT, linestyle=(0, (1, 2)), linewidth=1.1)
    ax.text(xs[0], CLAMP_MOPS, " DCOH allocation clamp %.0f" % CLAMP_MOPS,
            fontsize=8, color=INK_SOFT, va="bottom")

    # The headline of every one of these figures is that the curves LIE ON TOP OF
    # EACH OTHER, which a reader can mistake for "only one source was plotted".
    # State the measured spread in ink so the overlap is a result, not an
    # ambiguity. Measured over the points at 512 KiB and above, where the
    # per-task ramp is finished and every row is on its own plateau or clamp.
    spread = _plateau_spread(curves, hint)
    if spread:
        lo, hi, n = spread
        ax.text(0.985, 0.03,
                "%d sources, %d points >= 512 KiB:\n"
                "%.1f - %.1f Mops/s (%.1f %% spread)"
                % (drawn, n, lo, hi, 100.0 * (hi - lo) / lo),
                transform=ax.transAxes, ha="right", va="bottom", fontsize=8,
                color=INK_SOFT)
    style_axis(ax, xs, ylabel="Mops/s (hardware frame)")
    ax.set_xlabel("working set (walked window)", fontsize=9, color=INK_SOFT)
    if hint == "nc":
        title = ("Where the line lives vs what the device gets — `nc` ruler\n"
                 "RdCurr never allocates in the DCOH, so no device-cache "
                 "overlay sits between the reader and the source path")
    else:
        title = ("Where the line lives vs what the device gets — `%s` ruler\n"
                 "an allocating hint: the DCOH sits between the reader and the "
                 "source below its 256 KiB capacity" % hint)
    ax.set_title(title, fontsize=12, color=INK, pad=12)
    # The empty quadrant moves with the hint: `nc` rises to a plateau and leaves
    # the bottom-right free, while an allocating hint falls off the 256 KiB
    # cliff and leaves the top-right free.  Let matplotlib place it rather than
    # hard-coding a corner that is right for one figure and wrong for the other.
    ax.legend(handles=handles, loc="best", fontsize=8, frameon=False, ncol=2)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def fig_cold(curves, path, hint):
    """The cold family for one hint: every point is R x (re-establish the
    source, stream ONE pass), so the placement is genuine at every size and
    the DCOH never serves a measured pass from a previous pass's allocation.
    Cold curves only — the steady-state family has its own figure
    (bw_source_<hint>.png), and overlaying it here only crowded the axis."""
    fig, ax = plt.subplots(figsize=(11.0, 6.0))
    xs = tick_sizes(curves)
    handles, drawn = [], 0
    for row in ROW_ORDER:
        c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
        if not c or not c.repeat:
            continue
        meta = ROW_META.get(row, {})
        cold = sorted(c.repeat, key=lambda p: p.ws)
        lh = draw_series(ax, c, ROW_COLOR[row], ROW_MARK[row],
                         linestyle=ROW_STYLE.get(row, "-"),
                         label="%s — %s" % (row, meta.get("struct", "")),
                         pts=cold)
        if lh:
            handles.append(lh)
        drawn += 1
    if not drawn:
        plt.close(fig)
        return False
    ax.axhline(CLAMP_MOPS, color=INK_SOFT, linestyle=(0, (1, 2)), linewidth=1.1)
    ax.text(xs[0], CLAMP_MOPS, " DCOH allocation clamp %.0f" % CLAMP_MOPS,
            fontsize=8, color=INK_SOFT, va="bottom")
    style_axis(ax, xs, ylabel="Mops/s (hardware frame)")
    ax.set_xlabel("working set (walked window)", fontsize=9, color=INK_SOFT)
    ax.set_title("COLD read by SOURCE — `%s` ruler\n"
                 "each point: re-establish the source, measure ONE pass "
                 "(x12, after a discarded warm-up) — no measured pass is served "
                 "from a previous pass's DCOH allocation" % hint,
                 fontsize=12, color=INK, pad=12)
    # Pinned, not "best": all three hint figures are read side by side, and
    # "best" moves the box between them as the free space changes.
    ax.legend(handles=handles, loc="lower right", fontsize=8, frameon=False,
              ncol=2)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def fig_cold_witness(curves, path):
    """Where the data was actually served from, on the cold family: the
    one-pass CAS witness (cas/op ~ 0 = served on-chip, ~ 1 = every op reached
    DRAM) against the working set.  The witness flip along each row is the
    residency edge of the named structure as seen by the device's own reads —
    visible even where the RATE cannot move (both rulers sit below every host
    path).  Remote-homed rows (s0_*) are omitted: their home issues a
    speculative DRAM read whatever the true source, so CAS is not a location
    witness there (analysis §4.2)."""
    rows = [r for r in ROW_ORDER if ROW_META.get(r, {}).get("cas_valid", True)]
    panels = [h for h in HINTS
              if any(curves.get("SRC.%s.RD_%s" % (r, h.upper())) is not None
                     and curves["SRC.%s.RD_%s" % (r, h.upper())].repeat
                     for r in rows)]
    if not panels:
        return False
    fig, axes = plt.subplots(len(panels), 1, figsize=(11.0, 3.0 * len(panels)),
                             sharex=True, squeeze=False)
    xs = tick_sizes(curves)
    handles = []
    for i, hint in enumerate(panels):
        ax = axes[i][0]
        for row in rows:
            c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not c or not c.repeat:
                continue
            pts = [p for p in sorted(c.repeat, key=lambda q: q.ws)
                   if p.ok and p.cas_rd is not None]
            if not pts:
                continue
            lh = ax.plot([p.ws for p in pts], [p.cas_rd for p in pts],
                         color=ROW_COLOR[row], marker=ROW_MARK[row],
                         markersize=4.5, linewidth=1.6,
                         label="%s — %s" % (row,
                                            ROW_META[row].get("struct", "")))
            if i == 0:
                handles.append(lh[0])
            cap = ROW_META.get(row, {}).get("capacity")
            if cap:
                ax.axvline(cap, color=ROW_COLOR[row], linestyle=(0, (2, 3)),
                           linewidth=0.9, alpha=0.5, zorder=1)
        for y, lab in ((0.05, "on-chip"), (0.5, "flip"), (1.0, "all DRAM")):
            ax.axhline(y, color=INK_SOFT, linestyle=(0, (1, 3)), linewidth=0.8,
                       zorder=1)
            ax.text(1.002, y, lab, transform=ax.get_yaxis_transform(),
                    fontsize=7, color=INK_SOFT, va="center")
        # Below the floor the per-pass bracket's own read-overhead window
        # dominates the count (few ops per pass), so a high reading there is
        # bracket noise, not a placement verdict.  Span from the ladder's own
        # minimum: axvspan(0, ...) on a log axis would drag the view to ~0.
        ax.axvspan(min(xs) * 0.6, COLD_CAS_WS_FLOOR, color=GRID, alpha=0.35,
                   zorder=0)
        if i == 0:
            ax.text(COLD_CAS_WS_FLOOR, 1.24, " < %s: witness under-powered "
                    "(bracket-floor noise) " % fmt_size(COLD_CAS_WS_FLOOR),
                    fontsize=7, color=INK_SOFT, ha="right", va="top")
        style_axis(ax, xs, ylabel="imc_cas_rd / op")
        ax.set_xlim(min(xs) * 0.6, max(xs) * 1.4)
        ax.set_ylim(-0.08, 1.3)
        ax.text(0.01, 0.96, "`%s`" % hint, transform=ax.transAxes,
                fontsize=10, color=INK, va="top", fontweight="bold")
    axes[-1][0].set_xlabel("working set (walked window)", fontsize=9,
                           color=INK_SOFT)
    fig.suptitle("COLD reads: where the data was actually served from\n"
                 "one-pass CAS witness per size; a row's flip marks the "
                 "residency edge of its named structure (dashed vertical = "
                 "declared capacity). s0_* rows omitted: CAS is speculative "
                 "at a remote home.",
                 fontsize=11, color=INK)
    fig.legend(handles=handles, loc="lower center", ncol=2, frameon=False,
               fontsize=8, bbox_to_anchor=(0.5, -0.01))
    fig.tight_layout(rect=(0, 0.05, 1, 0.92))
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def fig_knee_table(curves, path):
    """Plateau and knee per curve, as a figure so it can travel with the plots."""
    rows = []
    for row in ROW_ORDER:
        for h in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, h.upper()))
            if not c or not c.pts:
                continue
            a = analyse(c)
            rows.append([c.name.replace("SRC.", ""),
                         fmt_size(a["capacity"]) if a["capacity"] else "—",
                         "%.0f" % a["plateau"] if a["plateau"] else "—",
                         fmt_size(a["knee"]) if a["knee"] else "—",
                         "%.0f" % a["tail"] if a["tail"] else "—",
                         "%+.0f%%" % a["step_pct"] if a["step_pct"] is not None else "—",
                         a["clamp"][2] if a["clamp"] else "—"])
    if not rows:
        return False
    fig, ax = plt.subplots(figsize=(11.0, 0.34 * len(rows) + 1.4))
    ax.set_axis_off()
    t = ax.table(cellText=rows,
                 colLabels=["curve", "declared cap", "plateau Mops/s", "knee",
                            "tail Mops/s", "step", "clamp verdict"],
                 loc="center", cellLoc="left")
    t.auto_set_font_size(False)
    t.set_fontsize(8)
    t.scale(1, 1.25)
    for (r, _), cell in t.get_celld().items():
        cell.set_edgecolor(GRID)
        if r == 0:
            cell.set_text_props(color=INK, fontweight="bold")
        else:
            cell.set_text_props(color=INK)
    ax.set_title("Plateau, knee and clamp verdict per source curve",
                 fontsize=12, color=INK, pad=14)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    return True


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out-dir", default=None)
    args = ap.parse_args(argv)

    curves, _ = load(args.csv)
    if not curves:
        print("[plot_source_curves] no SRC.* curves in %s" % args.csv)
        return 1

    out_dir = args.out_dir or os.path.join(
        os.path.dirname(os.path.abspath(args.csv)), "plots")
    os.makedirs(out_dir, exist_ok=True)

    made = []
    for name, fn in (("bw_source_panels.png", fig_panels),
                     ("bw_source_knees.png", fig_knee_table)):
        path = os.path.join(out_dir, name)
        if fn(curves, path):
            made.append(path)
    for hint in HINTS:
        path = os.path.join(out_dir, "bw_source_%s.png" % hint)
        if fig_money(curves, path, hint):
            made.append(path)

    # The cold family, when a dense repeat ladder was run (bw_sweep
    # --cold-curves).  The spot repeat cells of a steady run (3 sizes) are not
    # a curve; require enough points to draw one.
    if any(len(c.repeat) >= 4 for c in curves.values()):
        for hint in HINTS:
            path = os.path.join(out_dir, "bw_cold_%s.png" % hint)
            if fig_cold(curves, path, hint):
                made.append(path)
        path = os.path.join(out_dir, "bw_cold_witness.png")
        if fig_cold_witness(curves, path):
            made.append(path)

    for p in made:
        print("[plot_source_curves] %s" % p)
    return 0


if __name__ == "__main__":
    sys.exit(main())
