#!/usr/bin/env python3
"""rw_panel - the one panel shape shared by the mod_imc rw figures.

Used by plot_probe_pressure.py (the paper's Path 2 panels) and by
path2/plot_path2_rw.py and path4/plot_path4_rw.py.  Those scripts own only
what differs (data, hue, marker, axis ranges); the drawing lives here.

THE PANEL (design canvas):
    x = verified DRAM bandwidth of the PRESSURE, GB/s (target controller CAS)
    y = ADDED probe latency, ns: loaded p50 minus the matched-solo p50
Four series per panel, one per (probe_path, imc_rel) = the CSV's `line_id`:
    colour + marker = the probe path;  line style = the iMC arm (solid same,
    dashed/dotted diff).  Optional p25/p75 I-bars, optional queue-witness lines
    on a right-hand axis.  The key is factored: one row of paths (markers), one
    row of arms (lines), one row of witnesses.

Main entry points: read_points, draw_panel, draw_into, add_legend,
autosize_key, save_three, draw_preview. [C1]
"""
from __future__ import annotations

import csv
import os
import sys

from matplotlib.ticker import FixedLocator

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))   # doc/writing/plots
from paperstyle import (INK, FS_ANNOT, D_DATA_LW, D_MARKER_SIZE,  # noqa: E402
                        D_MARKER_EDGE_LW, LEGEND_KW, FS_D_LEGEND,
                        FS_D_TICK, FIG_H_PAIR, FIG_W_DESIGN,
                        D_LEGEND_EDGE_LW,
                        apply_design_rc, frame_axes_design,
                        frame_legend_design,
                        fit_left_margin, fit_bottom_margin, new_figure,
                        ink_overflow, autosize_legend, axes_clearance,
                        remove_legend)

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── identifiers and spellings ───────────────────────────────────────────────
#: The four `probe_path` identifiers; `InterC/D` is folded onto `InterCD`. [C2]
PROBE_PATHS = ("IntraC", "InterD", "InterC", "InterCD")
#: How a probe path is spelled in the key (and so in the caption). [C30]
PATH_SPELL = {"IntraC": "IntraC", "InterD": "InterD",
              "InterC": "InterC", "InterCD": "InterC/D"}
#: How an iMC arm is spelled in the key. [C31]
ARM_SPELL = {"same": "same iMC", "diff": "diff iMC"}

#: CSV columns read as floats; an empty or absent cell becomes NaN (a gap).
FLOAT_COLS = ("bw_med_gbps", "bw_lo_gbps", "bw_hi_gbps",
              "dlat_med_ns", "dlat_lo_ns", "dlat_hi_ns",
              "dlat_p25_ns", "dlat_p75_ns",
              # the queue witnesses (2026-09-02) [C3]
              "rpq_res_ns", "rpq_depth", "wpq_res_ns", "wpq_depth",
              "rrq_res_ns", "rpq_res_delta_ns", "wpq_res_delta_ns",
              "rrq_res_delta_ns")

# ── points and I-bars ───────────────────────────────────────────────────────
#: Draw a rung that missed the rep floor as a hollow, unconnected marker?
#: False since 2026-09-01 (user: fill it). [C7]
HOLLOW_UNADMITTED = False
#: Draw the p25/p75 spread bar behind each point (on everywhere since 2026-09-01). [C8]
SPREAD_DEFAULT = True
#: The spread bar's darkness and width (fraction of the curve's width). [C9]
SPREAD_ALPHA = 0.80
SPREAD_LW_FRAC = 0.70
SPREAD_CAP_FRAC = 0.34        # cap size, as a fraction of D_MARKER_SIZE

# ── queue witnesses (2026-09-02) ────────────────────────────────────────────
#: Thinner than the curve, no marker; same = dashed, diff = dotted. [C15]
WITNESS_LW_FRAC = 0.55
WITNESS_DASH = {"same": (4.0, 2.5), "diff": (1.0, 2.0)}
#: Right-axis tick steps, so its gridlines land on the left axis's.
NICE_STEPS = (1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500)
#: The shorter spellings a right-axis title walks when it does not fit. [C19]
RIGHT_TITLE_CUTS = {
    "Added Residency (ns)": ["Added\nResidency (ns)", "Residency (ns)",
                             "(ns)"],
}
#: How far a rotated right title may overhang its box (inches of ink). [C20]
RIGHT_TITLE_SLACK_IN = 0.04
#: White kept right of the right-axis ink, inches (same as the left edge). [C24]
RIGHT_EDGE_PAD_IN = 0.06

# ── the key ─────────────────────────────────────────────────────────────────
#: One size, the family's (2026-09-08). [C43]
FS_RW_LEGEND = FS_D_LEGEND
#: Tighter than matplotlib's default packing, on purpose. [C44]
LEGEND_PACK = dict(handlelength=1.0, handletextpad=0.3, labelspacing=0.12,
                   borderpad=0.18, columnspacing=0.5)
#: Minimum daylight between the key and the nearest curve, points. [C45]
LEGEND_MIN_PT = 4.0
#: The corners the key may take, in preference order. [C46]
LEGEND_LOCS = ("upper left", "upper center", "upper right",
               "center left", "lower right")

# ── panel canvas ────────────────────────────────────────────────────────────
PANEL_TOP_PAD_IN = 0.04       # canvas top -> top spine, before the margin fit
PANEL_LEFT_PAD_IN = 0.06      # canvas left edge -> y title


# ════ data ═══════════════════════════════════════════════════════════════════

def _imc_rel(value):
    """`same_imc` -> `same`, `different_imc` -> `diff`; either spelling is
    accepted. [C4]
    """
    v = value.strip().lower()
    if v.startswith("same"):
        return "same"
    if v.startswith("diff"):
        return "diff"
    raise ValueError("unknown imc_rel %r (want same*/diff*)" % value)


def _probe_path(value):
    """`InterC/D` -> `InterCD`; everything else must already be an identifier."""
    v = value.strip().replace("/", "")
    if v not in PROBE_PATHS:
        raise ValueError("unknown probe_path %r (want one of %s)"
                         % (value, ", ".join(PROBE_PATHS)))
    return v


def read_points(path):
    """One frozen <fig>/data/<direction>_points.csv -> a list of dicts, sorted
    by achieved bandwidth.  Never touches log/. [C5]
    """
    with open(path) as f:
        rows = [r for r in csv.DictReader(f)]
    for r in rows:
        for k in FLOAT_COLS:
            # An empty OR absent stat column is NaN, i.e. a gap in the line. [C6]
            v = r.get(k)
            r[k] = float(v) if v not in ("", None) else float("nan")
        r["admitted"] = int(r["admitted"])
        r["n_admitted"] = int(r["n_admitted"])
        r["imc_rel"] = _imc_rel(r["imc_rel"])
        r["probe_path"] = _probe_path(r["probe_path"])
    # parked first, then the ladder by achieved bandwidth: the x axis is what
    # was MEASURED, so the drawing order follows x, not the requested level.
    rows.sort(key=lambda r: r["bw_med_gbps"])
    return rows


#: The y values a panel puts INK on, per spread setting. [C12]
def y_keys(spread):
    return (("dlat_med_ns", "dlat_p25_ns", "dlat_p75_ns") if spread
            else ("dlat_med_ns",))


def _warn_out_of_range(rows, series, ylim, spread=SPREAD_DEFAULT):
    """Print every DRAWN point the y range cannot hold (it would be clipped
    silently).  NaN is a gap, not a clip. [C13]
    """
    lo, hi = ylim
    bad = []
    for s in series:
        for r in rows:
            if (r["probe_path"], r["imc_rel"]) != (s["probe_path"],
                                                   s["imc_rel"]):
                continue
            for key in y_keys(spread):
                v = r[key]
                if v == v and not lo <= v <= hi:          # [C14]
                    bad.append((r["line_id"], r["rate_level"], key, v))
    if bad:
        print("  WARN y range %s cannot hold: %s" % (ylim, bad))
    return bad


# ════ drawing one panel ══════════════════════════════════════════════════════

def _draw_series(ax, rows, *, line_id, colour, marker, dashes=None,
                 spread=SPREAD_DEFAULT):
    """One series: the p25/p75 bar (if @spread), the line through admitted
    rungs, the markers.  Artists are labelled @line_id; the bars "_spread". [C10]
    """
    # A rung with no admitted rep has NaN stats and is not drawable. [C11]
    have = [r for r in rows
            if r["dlat_med_ns"] == r["dlat_med_ns"]
            and r["bw_med_gbps"] == r["bw_med_gbps"]]
    if HOLLOW_UNADMITTED:
        ok = [r for r in have if r["admitted"]]
        no = [r for r in have if not r["admitted"]]
    else:
        ok, no = have, []
    dash_kw = {} if dashes is None else {"dashes": dashes}

    # The bar goes down FIRST and at a low zorder: context, never covering a point.
    if spread:
        bar = [r for r in have
               if r["dlat_p25_ns"] == r["dlat_p25_ns"]
               and r["dlat_p75_ns"] == r["dlat_p75_ns"]]
        if bar:
            ax.errorbar([r["bw_med_gbps"] for r in bar],
                        [r["dlat_med_ns"] for r in bar],
                        yerr=[[r["dlat_med_ns"] - r["dlat_p25_ns"] for r in bar],
                              [r["dlat_p75_ns"] - r["dlat_med_ns"] for r in bar]],
                        fmt="none", ecolor=colour,
                        elinewidth=SPREAD_LW_FRAC * D_DATA_LW,
                        capsize=D_MARKER_SIZE * SPREAD_CAP_FRAC,
                        capthick=SPREAD_LW_FRAC * D_DATA_LW,
                        alpha=SPREAD_ALPHA, zorder=3, label="_spread")

    # The connecting line joins ADMITTED rungs only.
    if len(ok) >= 2:
        ax.plot([r["bw_med_gbps"] for r in ok], [r["dlat_med_ns"] for r in ok],
                color=colour, lw=D_DATA_LW, zorder=4, label=line_id,
                solid_capstyle="round", **dash_kw)

    if ok:
        ax.plot([r["bw_med_gbps"] for r in ok], [r["dlat_med_ns"] for r in ok],
                ls="none", marker=marker, ms=D_MARKER_SIZE, color=colour,
                mfc=colour, mec=colour, mew=D_MARKER_EDGE_LW, zorder=5,
                label=line_id)
    if no:
        ax.plot([r["bw_med_gbps"] for r in no], [r["dlat_med_ns"] for r in no],
                ls="none", marker=marker, ms=D_MARKER_SIZE, color=colour,
                mfc="white", mec=colour, mew=D_MARKER_EDGE_LW, zorder=5,
                label=line_id)


def _witness_right_axis(ax, values, ylim, yticks, label):
    """A twin y axis whose gridlines coincide with the left axis's: scale 1:1
    when the witness fits the left range, else the left axis times one factor
    k.  Returns (ax2, k). [C16]
    """
    lo, hi = ylim
    step_l = (yticks[1] - yticks[0]) if len(yticks) > 1 else (hi - lo)
    top = max(values) if values else 1.0
    if top <= hi:
        k = 1.0                           # it fits: same unit, same zero [C17]
    else:
        need = top / max(1, len(yticks) - 1)
        step_r = next((s for s in NICE_STEPS if s >= need), NICE_STEPS[-1])
        k = step_r / float(step_l)
    ax2 = ax.twinx()
    ax2.set_ylim(lo * k, hi * k)
    ax2.yaxis.set_major_locator(FixedLocator([t * k for t in yticks]))
    # One size for every axis title; words are cut, not the size. [C18]
    _fit_right_title(ax2, label)
    ax2.grid(False)                     # the LEFT axis owns the rules
    return ax2, k


def _fit_right_title(ax2, label):
    """Draw the right-axis title at FS_D_TICK, walking RIGHT_TITLE_CUTS until
    its ink fits the box (+ slack).  Returns the spelling drawn. [C21]
    """
    fig = ax2.figure
    # Remember the FULL spelling: a refit starts again from it. [C22]
    full = getattr(ax2, "_rw_title_full", None) or label
    ax2._rw_title_full = full
    text = full
    slack = RIGHT_TITLE_SLACK_IN * fig.dpi
    for text in [full] + RIGHT_TITLE_CUTS.get(full, []):
        ax2.set_ylabel(text, fontsize=FS_D_TICK)
        fig.canvas.draw()
        ink = ax2.yaxis.label.get_window_extent().height
        box = ax2.get_window_extent().height
        if ink <= box + slack:
            return text
        print("  right title %r is %.0f px of ink in a %.0f px box "
              "(+%.0f px slack) -- cutting" % (text, ink, box, slack))
    return text


def refit_secondary_titles(ax):
    """Re-fit the right-axis titles once the margins have stopped moving
    (the bottom-margin fit makes the box shorter). [C23]
    """
    for ax2 in getattr(ax, "_rw_secondary", ()):
        _fit_right_title(ax2, getattr(ax2, "_rw_title_full", None)
                         or ax2.yaxis.label.get_text())


def fit_secondary_right_margin(fig, ax, pad_in=RIGHT_EDGE_PAD_IN):
    """Pull the right spine in until the RIGHT-axis ink (title and tick labels)
    keeps pad_in of white.  None if there is no right axis or it already fits. [C25]
    """
    items = []
    for ax2 in getattr(ax, "_rw_secondary", ()):
        if ax2.yaxis.label.get_text():
            items.append(ax2.yaxis.label)
        items += [t for t in ax2.get_yticklabels() if t.get_text()]
    if not items:
        return None
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    w_px = fig.get_figwidth() * fig.dpi
    x1_px = max(i.get_window_extent(r).x1 for i in items)
    over = x1_px - (w_px - pad_in * fig.dpi)
    if over <= 0:
        return None
    right = fig.subplotpars.right - over / w_px
    fig.subplots_adjust(right=right)
    return right


def draw_into(ax, rows, *, series, xlabel, ylabel, xlim, ylim, xticks,
              yticks, spread=SPREAD_DEFAULT, witness=None):
    """Draw one rw panel INTO an existing Axes (so a review sheet can grid it).

    @series: the four line specs {probe_path, imc_rel, colour, marker, dashes,
    label}.  @witness: [{col, label, key_label}] queue-witness specs, all drawn
    on one right-hand axis. [C26]
    """
    _warn_out_of_range(rows, series, ylim, spread=spread)
    for s in series:
        sub = [r for r in rows
               if r["probe_path"] == s["probe_path"]
               and r["imc_rel"] == s["imc_rel"]]
        # A spec that matches nothing would silently draw a three-line panel. [C27]
        if not sub:
            raise ValueError("series %s-%s matched no row in the frozen CSV"
                             % (s["probe_path"], s["imc_rel"]))
        _draw_series(ax, sub,
                     line_id="%s-%s" % (s["probe_path"], s["imc_rel"]),
                     colour=s["colour"], marker=s["marker"],
                     dashes=s.get("dashes"), spread=spread)

    ax.set_xlim(*xlim)
    ax.set_ylim(*ylim)
    ax.xaxis.set_major_locator(FixedLocator(xticks))
    ax.yaxis.set_major_locator(FixedLocator(yticks))
    ax.set_xlabel(xlabel, fontsize=FS_D_TICK)      # one size (2026-09-08)
    ax.set_ylabel(ylabel, fontsize=FS_D_TICK)

    # Queue witnesses: all on ONE right axis, under the curves. [C28]
    witness = [w for w in (witness or [])
               if any(isinstance(r.get(w["col"]), float)
                      and r[w["col"]] == r[w["col"]] for r in rows)]
    secondary = []
    if witness:
        vals = [abs(r[w["col"]]) for w in witness for r in rows
                if isinstance(r.get(w["col"]), float)
                and r[w["col"]] == r[w["col"]]]
        target, k = _witness_right_axis(ax, vals, ylim, yticks,
                                        witness[0]["label"])
        secondary.append(target)
    for spec in witness:
        col = spec["col"]
        for s in series:
            sub_ = [r for r in rows
                    if r["probe_path"] == s["probe_path"]
                    and r["imc_rel"] == s["imc_rel"]
                    and isinstance(r.get(col), float) and r[col] == r[col]]
            if not sub_:
                continue
            sub_ = sorted(sub_, key=lambda r: r["bw_med_gbps"])
            target.plot([r["bw_med_gbps"] for r in sub_],
                        [r[col] for r in sub_],
                        color=s["colour"], lw=D_DATA_LW * WITNESS_LW_FRAC,
                        dashes=WITNESS_DASH[s["imc_rel"]], marker="none",
                        zorder=2, solid_capstyle="butt")
    frame_axes_design(ax, secondary=tuple(secondary))
    # Kept so the caller can re-fit the right titles once the margins are final. [C29]
    ax._rw_secondary = tuple(secondary)
    return ax


# ════ the key ════════════════════════════════════════════════════════════════

def key_rows(series, witness=None):
    """The factored key: [paths (marker handles), arms (INK line handles),
    witnesses (thin INK line handles)], empty rows dropped. [C32]
    """
    from matplotlib.lines import Line2D

    # Dedupe in DRAW ORDER. [C33]
    seen_p, seen_a, paths, arms = set(), set(), [], []
    for s in series:
        if not s.get("label"):
            continue
        if s["probe_path"] not in seen_p:
            seen_p.add(s["probe_path"])
            paths.append(s)
        if s["imc_rel"] not in seen_a:
            seen_a.add(s["imc_rel"])
            arms.append(s)

    # A series may name its own key entry (`path_label` / `arm_label`): a
    # borrower whose arm is a CHA, not an iMC, spells the row itself. [C84]
    row_path = [Line2D([], [], color=s["colour"], marker=s["marker"],
                       ls="none", ms=D_MARKER_SIZE, mfc=s["colour"],
                       mec=s["colour"], mew=D_MARKER_EDGE_LW,
                       label=s.get("path_label")
                       or PATH_SPELL.get(s["probe_path"], s["probe_path"]))
                for s in paths]
    row_arm = [Line2D([], [], color=INK, lw=D_DATA_LW, marker="none",
                      dashes=s.get("dashes") or (None, None),
                      label=s.get("arm_label")
                      or ARM_SPELL.get(s["imc_rel"], s["imc_rel"]))
               for s in arms]
    # One entry per witness KIND, not per witness line. [C34]
    row_wit = [Line2D([], [], color=INK, lw=D_DATA_LW * WITNESS_LW_FRAC,
                      dashes=WITNESS_DASH["same"], label=w["key_label"])
               for w in (witness or [])]

    return [r for r in (row_path, row_arm, row_wit) if r]


def key_ncol(rows, ncol=2):
    """The column count the factored key needs: one per entry in its widest row."""
    return max(ncol, max(len(r) for r in rows))


def key_handles(rows, ncol):
    """The rows flattened COLUMN by column, the way matplotlib fills a legend,
    so the drawn box reads as rows.  At ncol 1: plain concatenation. [C35]
    """
    if ncol <= 1:
        return [h for r in rows for h in r]
    return [r[i] for i in range(ncol) for r in rows if i < len(r)]


def add_legend(ax, series, loc="upper left", ncol=None, witness=None,
               fontsize=None, pack=None):
    """Build the factored key at a GIVEN size and corner.  @ncol None = the
    key's own column count.  @pack overrides LEGEND_PACK. [C36] [C37]
    """
    rows = key_rows(series, witness)
    ncol = key_ncol(rows) if ncol is None else ncol
    leg = ax.legend(handles=key_handles(rows, ncol), loc=loc, ncol=ncol,
                    fontsize=FS_RW_LEGEND if fontsize is None else fontsize,
                    **dict(LEGEND_KW, **dict(LEGEND_PACK, **(pack or {}))))
    frame_legend_design(leg)
    leg.set_zorder(10)
    return leg


def panel_clearance(fig, ax):
    """f(legend frame boxes) -> daylight to ALL the panel's ink, inches: curves,
    markers, I-bars and the witness lines on the twin axis. [C38]
    """
    return axes_clearance(fig, ax, *getattr(ax, "_rw_secondary", ()))


def autosize_key(fig, ax, series, witness=None, locs=None):
    """Place the key at FS_RW_LEGEND in the corner with the widest daylight
    (a corner that already clears LEGEND_MIN_PT ends the search).  The shape is
    fixed: the key's own column count, no L.
    Returns (legend, loc, fontsize, gap_in). [C39]
    """
    rows = key_rows(series, witness)
    nat = key_ncol(rows)
    handles = key_handles(rows, nat)
    clear = panel_clearance(fig, ax)

    # Nothing built during the search survives: the winner is rebuilt at the end. [C40]
    best = None
    for loc in (LEGEND_LOCS if locs is None else locs):
        arts, fs, shape, gap = autosize_legend(
            fig, ax, handles, clear, loc=loc,
            ceiling=FS_RW_LEGEND, ncols=(nat,), split_tops=[],
            min_gap_in=LEGEND_MIN_PT / 72.0, legend_kw=LEGEND_PACK,
            order=lambda items, nc: key_handles(rows, nc),
            edge_lw=D_LEGEND_EDGE_LW)
        remove_legend(arts)
        if best is None or (fs, gap) > (best[0], best[1]):
            best = (fs, gap, loc, shape[1])
        if fs >= FS_RW_LEGEND and gap >= LEGEND_MIN_PT / 72.0:
            break
    fs, gap, loc, ncol = best
    # borderaxespad 0: the sizer measured every candidate flush to the corner. [C41]
    leg = add_legend(ax, series, loc=loc, ncol=ncol, witness=witness,
                     fontsize=fs, pack=dict(borderaxespad=0.0))
    print("  legend %.1f pt at %-13s ncol %d, %.1f pt of design-canvas "
          "daylight to the nearest ink" % (fs, loc, ncol, gap * 72.0))
    return leg, loc, fs, gap


def legend_daylight(fig, ax, leg):
    """[(line_id, gap_pt)] from the legend box to each drawn curve, nearest
    first (segments interpolated, display space). [C42]
    """
    import numpy as np

    fig.canvas.draw()
    renderer = fig.canvas.get_renderer()
    per_pt = 72.0 / fig.dpi
    bb = leg.get_window_extent(renderer)

    out = {}
    for ln in ax.lines:
        lid = ln.get_label()
        xy = ln.get_xydata()
        if not lid or lid.startswith("_") or len(xy) == 0:
            continue
        disp = ax.transData.transform(xy)
        if len(disp) > 1:                      # interpolate: a legend can sit
            seg = []                           # beside a long segment, not
            for a, b in zip(disp[:-1], disp[1:]):    # only beside a vertex
                t = np.linspace(0, 1, 96)[:, None]
                seg.append(a + (b - a) * t)
            disp = np.vstack(seg)
        dx = np.maximum.reduce([bb.x0 - disp[:, 0], disp[:, 0] - bb.x1,
                                np.zeros(len(disp))])
        dy = np.maximum.reduce([bb.y0 - disp[:, 1], disp[:, 1] - bb.y1,
                                np.zeros(len(disp))])
        g = float(np.hypot(dx, dy).min()) * per_pt
        out[lid] = min(out.get(lid, 1e9), g)
    return sorted(out.items(), key=lambda kv: kv[1])


def report_legend(fig, ax, leg, *, min_pt=2.0):
    """Print legend_daylight(), flagging anything the legend crowds."""
    gaps = legend_daylight(fig, ax, leg)
    worst = gaps[0]
    print("  legend daylight: nearest %s %.1f pt%s   (%s)"
          % (worst[0], worst[1], "  <-- FIX" if worst[1] < min_pt else "",
             ", ".join("%s %.0f" % (k, v) for k, v in gaps[1:])))
    return gaps


# ════ a whole panel, a review sheet, the three files ═════════════════════════

def _fit_side_overflow(fig, ax, xlabel):
    """Pull the left/right spine in until no text overflows those sides: 2x the
    overhang for the axes-centred x title, 1x for spine-anchored ink.  The
    right-axis title is refitted first, inside the loop. [C50]
    """
    for _ in range(3):
        refit_secondary_titles(ax)
        fit_secondary_right_margin(fig, ax)
        over = [o for o in ink_overflow(fig) if o[1] in ("right", "left")]
        if not over:
            break
        w_px = fig.get_figwidth() * fig.dpi
        for side in ("right", "left"):
            bad = [o[2] * (2.0 if o[0] == xlabel else 1.0)
                   for o in over if o[1] == side]
            if not bad:
                continue
            if side == "right":
                fig.subplots_adjust(right=fig.subplotpars.right
                                    - max(bad) / w_px)
            else:
                fig.subplots_adjust(left=fig.subplotpars.left
                                    + max(bad) / w_px)
        fit_bottom_margin(fig, ax)
        fit_bottom_margin(fig, ax)


def draw_panel(rows, *, series, xlabel, ylabel, xlim, ylim, xticks, yticks,
               legend_loc=None, height=None, witness=None):
    """One rw panel on its own design canvas.  Returns (fig, ax).

    The key's corner is measured (autosize_key) unless @legend_loc pins it. [C47]
    """
    # The design canvas; apply_design_rc() must already have run. [C48]
    fig, ax = new_figure("design",
                         height=FIG_H_PAIR if height is None else height)
    fig.subplots_adjust(top=1 - PANEL_TOP_PAD_IN / fig.get_figheight(), right=0.985)

    draw_into(ax, rows, series=series, xlabel=xlabel, ylabel=ylabel,
              xlim=xlim, ylim=ylim, xticks=xticks, yticks=yticks,
              witness=witness)
    # Margins BEFORE the key; bottom, left, bottom again. [C49]
    fit_bottom_margin(fig, ax)
    fit_left_margin(fig, ax, pad_in=PANEL_LEFT_PAD_IN)
    fit_bottom_margin(fig, ax)
    _fit_side_overflow(fig, ax, xlabel)
    refit_secondary_titles(ax)
    fit_secondary_right_margin(fig, ax)          # idempotent final check [C51]
    # Margins are final: now measure the key. [C52]
    leg, _loc, _fs, _gap = autosize_key(
        fig, ax, series, witness=witness,
        locs=None if legend_loc is None else (legend_loc,))
    # A second, per-curve daylight opinion. [C53]
    report_legend(fig, ax, leg, min_pt=LEGEND_MIN_PT)
    return fig, ax


def draw_preview(cells, out_pdf, out_png, *, suptitle, ncols=2):
    """A REVIEW SHEET, never a paper figure: a grid of panels, each with a
    title, plus a wrapped run line.  @cells: [(title, rows, draw_into kwargs)]. [C54]
    """
    import matplotlib.pyplot as plt
    import textwrap

    nrows = (len(cells) + ncols - 1) // ncols
    apply_design_rc()
    fig, axes = plt.subplots(nrows, ncols,
                             figsize=(ncols * FIG_W_DESIGN + 0.55,
                                      nrows * FIG_H_PAIR + 0.40 + 0.22 * nrows))
    flat = list(axes.flat) if hasattr(axes, "flat") else [axes]
    for ax, (title, rows, kw) in zip(flat, cells):
        wit = kw.pop("witness", None)
        draw_into(ax, rows, witness=wit, **kw)
        add_legend(ax, kw["series"], witness=wit)
        ax.set_title(title, fontsize=FS_D_TICK, color=INK, pad=2.0)
    for ax in flat[len(cells):]:
        ax.set_visible(False)
    # Wrap the run line; chars per line from the canvas width. [C55]
    w_in = fig.get_size_inches()[0]
    wrapped = textwrap.fill(suptitle, max(20, int(w_in * 72 / (0.50 * FS_D_TICK))))
    nlines = wrapped.count("\n") + 1
    fig.suptitle(wrapped, fontsize=FS_D_TICK, color=INK, linespacing=1.25)
    # Give the title band one line's worth of canvas per line it actually took.
    top = 1 - (0.055 + 0.035 * (nlines - 1)) * (2.0 / fig.get_size_inches()[1])
    fig.tight_layout(rect=(0, 0, 1, min(0.965, top)))
    for a in flat[:len(cells)]:
        refit_secondary_titles(a)
    fig.savefig(out_pdf)
    fig.savefig(out_png, dpi=200)
    plt.close(fig)
    print("  %s{.pdf,.png}" % out_pdf[:-4])


def save_three(fig, ax, outdir, stem, *, title, footer):
    """Clean PDF + clean PNG, then a self-contained _annotated.png on a wider,
    taller canvas (written after the clean files, so they are untouched). [C56]
    """
    import textwrap

    pdf = os.path.join(outdir, stem + ".pdf")
    png = os.path.join(outdir, stem + ".png")
    fig.savefig(pdf)                       # never bbox_inches="tight"
    fig.savefig(png, dpi=300)
    over = ink_overflow(fig)
    if over:
        print("  WARN ink outside the canvas: %s" % (over,))
    else:
        print("  ink_overflow: clean")

    # --- review sheet only, from here down [C57]
    w, h = fig.get_size_inches()
    box = ax.get_position()
    head_in, foot_in = 0.26, 0.34
    w2, h2 = 3.2, h + head_in + foot_in
    fig.set_size_inches(w2, h2)
    fig.set_facecolor("white")
    ax_w_in, ax_h_in = box.width * w, box.height * h
    fig.subplots_adjust()                       # drop any stale tight state
    ax.set_position([(box.x0 * w + (w2 - w) / 2) / w2,
                     (foot_in + box.y0 * h) / h2,
                     ax_w_in / w2,
                     ax_h_in / h2])
    # Wrap widths from the canvas: chars = width_in * 72 / (0.50 * fontsize).
    tw = int(w2 * 72 / (0.50 * FS_ANNOT))
    fw = int(w2 * 72 / (0.50 * 4.6))
    fig.suptitle(textwrap.fill(title, tw), fontsize=FS_ANNOT, color=INK,
                 y=1 - 0.02 / h2, va="top", linespacing=1.25)
    fig.text(0.012, 0.010, textwrap.fill(footer, fw), fontsize=4.6,
             color="#555555", ha="left", va="bottom", linespacing=1.35)
    fig.savefig(os.path.join(outdir, stem + "_annotated.png"), dpi=300)
    print("  %s{.pdf,.png,_annotated.png}" % os.path.join(outdir, stem))
    return pdf
