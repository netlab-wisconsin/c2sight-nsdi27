#!/usr/bin/env python3
"""Fig `rsf_ws_bw_lat` -- RS->HDM rows loaded against each row's OWN ceiling.

Draws six sheets, one axes per file, on the design canvas:
    _a        Achieved / Ceiling   vs offered load   does the row deliver?
    _b        p50 / Base p50       vs achieved BW    does the median slow down?
    _b_p95    p95 / Floor p95      vs offered load   does the tail inflate?  (PAPER)
    _controls_a / _controls_b / _controls_b_p95      the three 28 MB controls
    _c        Ceiling (Mop/s)      vs working set    is there a ceiling at all?
Colour + marker (+ dash) identify the working set.  `U` marks the unpaced
endpoint on the offered-load x (off on the paper sheet).

Data:    data/relative_load.csv, relative_load_16mb_mean.csv, ceiling_cells.csv,
         relative_load_ceilings.csv (extract_rsf_ws_bw_lat.py owns the reduction).
Output:  rsf_ws_bw_lat_*.{pdf,png} and *_annotated.png
Run:     python3 plot_rsf_ws_bw_lat.py [C36]
"""

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))   # doc/writing/plots

import matplotlib                                                 # noqa: E402
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                   # noqa: E402
from matplotlib.lines import Line2D                               # noqa: E402
from matplotlib.ticker import NullFormatter, NullLocator          # noqa: E402

from paperstyle import (apply_paper_rc, frame_axes_design,        # noqa: E402
                        frame_legend_design, fit_left_margin,
                        fit_bottom_margin, fit_y_title, axes_clearance,
                        ink_overflow, read_csv, LEGEND_KW_TIGHT,
                        INK, GRID, FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS, FS_D_LEGEND,
                        FS_D_INPLOT, D_LABEL_PAD, strip_canvas,
                        D_DATA_LW, D_MARKER_SIZE, H_SCALE_RSF_PAIR,
                        center_title_on_canvas, RSF_PAIR_MARGIN_IN,
                        set_margins_in)

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── canvas: one axes per file on the design canvas [C37]
FIG_W = FIG_W_DESIGN
FIG_H = FIG_H_PAIR            # the pair MUST share one height
H_SCALE = H_SCALE_RSF_PAIR    # strip-canvas sheets print 25 % shorter [C73]
D_TOP_PAD_IN = 0.09
FIRST_BOTTOM = 0.175          # first-guess bottom; then measured
RIGHT = 0.985
PAD_IN = 0.06                 # canvas edge -> outermost ink (bottom)

# ── line and marker weights ─────────────────────────────────────────────────
D_LW = 1.1 * D_DATA_LW
D_MS = D_MARKER_SIZE
D_MEW = 2.0                   # marker edge width
D_ELW = 1.4                   # I-bar width
ERR_CAP = 2.5
REF_LW, REF_DASH = 1.6, (4.0, 2.5)   # the grey reference line
LEG_DAYLIGHT_PT = 6.0         # least white between the legend and any ink
LEG_HANDLE_PT = 15.0          # b_p95 key: fixed handle, as on the pair's 8a [C74]

# ── working-set series (RS->HDM rows) ───────────────────────────────────────
WS = (12, 20, 28)
COL = {12: "#1a5fa0", 20: "#c99418", 28: "#a83a2e"}
MARK = {12: "o", 20: "s", 28: "D"}
DASH = {12: (None, None), 20: (4.5, 2.0), 28: (7.0, 2.0, 1.5, 2.0)}
C_UNSTABLE = "#3d8f5c"        # 16 MB: no stable ceiling; (c) and the p95 sheet [C38]
WS_ALL = (12, 16, 20, 28)
WS_P95 = (12, 16, 20, 28)     # the p95 sheet adds the 16 MB mean-ceiling row [C63]

# ── the 28 MB controls ──────────────────────────────────────────────────────
CTRL = (("s0_s0dram", 28, "RS->RS DRAM"), ("s0_s1dram", 28, "RS->LS DRAM"),
        ("s1_hdm", 28, "LS->HDM"))
CCOL = {"s0_s0dram": "#1a5fa0", "s0_s1dram": "#c99418", "s1_hdm": "#3d8f5c"}
CMARK = {"s0_s0dram": "o", "s0_s1dram": "s", "s1_hdm": "^"}
CDASH = {"s0_s0dram": (None, None), "s0_s1dram": (4.5, 2.0),
         "s1_hdm": (7.0, 2.0, 1.5, 2.0)}

# ── x axes ──────────────────────────────────────────────────────────────────
# Offered-load x: the unpaced endpoint is parked at U_X, past the last rung. [C39]
U_X = 1.30
X_LIM = (0.0, 1.44)           # room for the `U` label past the last point
X_TICKS = [0.0, 0.25, 0.50, 0.75, 1.00, 1.25]
X_LOAD_TITLE = "Offered Load (x Own Ceiling)"   # abbreviated, not shrunk [C49]
# Achieved-bandwidth x (sheet b): log scale. [C40]
X_BW_LIM = (0.35, 2000.0)
X_BW_TICKS = [1, 10, 100, 1000]
X_BW_LABELS = ["1", "10", "100", "1K"]   # `1K` not `1000`
X_BW_TITLE = "Achieved BW (GB/s)"       # the family's bandwidth name [C48]

# ── the three panel kinds [C50]
PANELS = {
    # [C51]
    "a": dict(ykey="achieved_fraction_med", norm=False, xkey=None,
              ylabel="Achieved / Ceiling", ylim=(0, 1.18),
              yticks=[0, 0.25, 0.50, 0.75, 1.00], refline="diagonal",
              legend_kw=LEGEND_KW_TIGHT),
    # [C52] [C53]
    "b": dict(ykey="p50_ns_med", norm=True, xkey="achieved_gbps_med",
              ylabel="p50 / Base p50", ylim=(0.92, 1.19),
              yticks=[0.95, 1.00, 1.05, 1.10, 1.15], refline="unity",
              legend_kw=LEGEND_KW_TIGHT),
    # the PAPER sheet: no I-bars, legend pushed into the corner [C54] [C55]
    "b_p95": dict(ykey="p95_ns_med", norm=True, xkey=None, iqr=False,
                  xlabel="BW Load Ratio",
                  ylabel="p95 Growth Ratio", ylim=(0.85, 1.50),
                  yticks=[1.0, 1.2, 1.4], refline="knee",
                  # one tight column on the short canvas, in the corner [C74]
                  legend_kw=dict(LEGEND_KW_TIGHT, borderaxespad=0.05,
                                 handlelength=LEG_HANDLE_PT / FS_D_LEGEND,
                                 handletextpad=0.30, labelspacing=0.15,
                                 borderpad=0.05)),
}

# ── sheet (c): every calibration cell per working set ───────────────────────
C_XLIM, C_YLIM = (9, 31), (150, 20000)
C_YTICKS, C_YLABELS = [200, 1000, 10000], ["200", "1K", "10K"]   # explicit ticks [C67]
C_CELL_MS = 0.38 * D_MS       # one calibration cell
C_JITTER = 0.30               # x jitter step between overlapping cells [C66]

# ── annotated renders (not for the paper) ───────────────────────────────────
ANNOT_FOOT = (
    "read, 22 workers, permute, prefetchers off, uncore pinned 2.3 GHz.  "
    "Each row is loaded against ITS OWN calibrated ceiling "
    "(median of 5 balanced_unpaced cells, IQR/median <= 0.05).  "
    "Points are the cross-repetition median of queue_load_admitted cells, "
    "I-bars the IQR; all markers solid; U (offered-load panels only) = "
    "the unpaced endpoint.  "
    "p50 is an integer ns count: on a 24-27 ns base one count is 4%, so only "
    "the 28 MB row's rise is a rise.  "
    "Data: log/rsf_ws_bwlat/sweepBR_read_*_br_formal, schema 5.  "
    "NOT for the paper -- the clean .pdf is.")
CEIL_FOOT = (
    "Every balanced_unpaced calibration cell, sampling off, --min-work-s 4.  "
    "A filled marker is a row whose ceiling passed the IQR/median <= 0.05 gate "
    "and therefore has a normalized ladder in (a) and (b).  16 MB has 25 cells "
    "spanning 6.1x and pool_split on every one of them, so it has no ceiling "
    "and no ladder.  A same-batch 20 MB control reproduced the first "
    "campaign's ceiling to 0.13%, so the spread is 16 MB's own.  "
    "NOT for the paper -- the clean .pdf is.")


# A series set: the keyword arguments render() takes for its curves.
TREAT = dict(
    keys=[("s0_hdm", w) for w in WS],
    labels=[f"{w} MB" for w in WS],
    colours={("s0_hdm", w): COL[w] for w in WS},
    marks={("s0_hdm", w): MARK[w] for w in WS},
    dashes={("s0_hdm", w): DASH[w] for w in WS})
# All four solid on the p95 sheet; a (0, 0) dash is drawn solid. [C64]
TREAT_P95 = dict(
    keys=[("s0_hdm", w) for w in WS_P95],
    labels=[f"{w} MB" for w in WS_P95],
    colours={("s0_hdm", w): COL.get(w, C_UNSTABLE) for w in WS_P95},
    marks={("s0_hdm", w): MARK.get(w, "^") for w in WS_P95},
    dashes={("s0_hdm", w): (0, 0) for w in WS_P95})
CONTROLS = dict(
    keys=[(p, w) for p, w, _ in CTRL],
    labels=[lab for _, _, lab in CTRL],
    colours={(p, w): CCOL[p] for p, w, _ in CTRL},
    marks={(p, w): CMARK[p] for p, w, _ in CTRL},
    dashes={(p, w): CDASH[p] for p, w, _ in CTRL})


# ════ data ═══════════════════════════════════════════════════════════════════

def load():
    """{(path_id, ws): [row dict]} from the frozen CSVs, rungs in x order.
    The 16 MB mean-ceiling row comes from its own file. [C41]
    """
    out = {}
    names = ["relative_load.csv"]
    if os.path.exists(os.path.join(HERE, "data", "relative_load_16mb_mean.csv")):
        names.append("relative_load_16mb_mean.csv")
    for name in names:
        for r in read_csv(os.path.join(HERE, "data", name)):
            key = (r["path_id"], int(float(r["ws_display_mb"])))
            out.setdefault(key, []).append(r)
    for v in out.values():
        v.sort(key=lambda r: (r["rung"] == "unpaced",
                              float(r["target_fraction"] or 0)))
    return out


def _f(r, k):
    return float(r[k]) if r.get(k) not in (None, "") else None


def series(rows, ykey, norm_to_floor=False, xkey=None):
    """[(x, y, lo_err, hi_err, saturated, split, is_unpaced, highmode)].

    Without `xkey`, x is `target_fraction` and the unpaced cell sits at U_X;
    with `xkey` (an absolute column) every point has a real x. [C42]
    """
    floor = None
    if norm_to_floor:
        paced = [r for r in rows if r["rung"] != "unpaced"]
        floor = _f(paced[0], ykey) if paced else None
        if not floor:
            return []
    pts = []
    for r in rows:
        y = _f(r, ykey)
        if y is None:
            continue
        q1, q3 = _f(r, ykey.replace("_med", "_q1")), \
            _f(r, ykey.replace("_med", "_q3"))
        unp = r["rung"] == "unpaced"
        if xkey:
            x = _f(r, xkey)
            if x is None or x <= 0.0:
                continue          # a log x cannot carry it; dropping is honest
        else:
            x = U_X if unp else float(r["target_fraction"])
        s = floor if norm_to_floor else 1.0
        lo = (y - q1) / s if q1 is not None else 0.0
        hi = (q3 - y) / s if q3 is not None else 0.0
        hm = r.get("n_p95_highmode")
        pts.append((x, y / s, max(lo, 0.0), max(hi, 0.0),
                    int(r["n_saturated"]) > int(r["n_cells"]) / 2,
                    int(r["n_pool_split"]) > 0, unp,
                    (int(hm), int(r["n_cells"])) if hm not in (None, "") else None))  # [C43]
    if xkey:
        pts.sort(key=lambda t: t[0])       # x order on an absolute x [C44]
    return pts


def load_cells():
    """{ws: [(mops, admitted, split)]} of the RS->HDM calibration cells."""
    out = {}
    for r in read_csv(os.path.join(HERE, "data", "ceiling_cells.csv")):
        if r["path_id"] != "s0_hdm" or not r["uniform_progress_mops"]:
            continue
        out.setdefault(int(r["ws_display_mb"]), []).append(
            (float(r["uniform_progress_mops"]),
             int(r["uniform_admitted"]), int(r["pool_split"])))
    return out


def load_ceilings():
    """{ws: (own_ceiling_mops, iqr_over_median)} for the rows that HAVE one."""
    out = {}
    for r in read_csv(os.path.join(HERE, "data", "relative_load_ceilings.csv")):
        if r["path_id"] == "s0_hdm" and r["own_ceiling_mops"]:
            out[int(float(r["ws_display_mb"]))] = (
                float(r["own_ceiling_mops"]),
                float(r["iqr_over_median"] or "nan"))
    return out


# ════ drawing ════════════════════════════════════════════════════════════════

def draw(ax, pts, colour, marker, dash, label_unpaced=True, iqr=True):
    """The line (with IQR I-bars unless iqr=False), then solid markers, then
    the `U` label on the unpaced point."""
    if not pts:
        return
    yerr = [[p[2] for p in pts], [p[3] for p in pts]] if iqr else None
    ax.errorbar([p[0] for p in pts], [p[1] for p in pts], yerr=yerr,
                color=colour, linewidth=D_LW, elinewidth=D_ELW, capsize=ERR_CAP,
                marker="", zorder=4).lines[0].set_dashes(
                    dash if dash[0] else (1, 0))
    for x, y, _lo, _hi, _sat, _split, unp, _hm in pts:
        ax.plot([x], [y], marker=marker, markersize=D_MS, color=colour,
                markerfacecolor=colour,     # solid always (2026-09-16)
                markeredgecolor=colour, markeredgewidth=D_MEW, zorder=5)
        if unp and label_unpaced:
            ax.annotate("U", (x, y), textcoords="offset points",
                        xytext=(7.0, -3.0), fontsize=FS_D_INPLOT,
                        color=colour,
                        zorder=6)


def draw_reference(ax, kind):
    """The grey reference: the diagonal (a), y = 1 (b), or the 1.10 tail
    threshold (b_p95)."""
    ref = dict(color=GRID, linewidth=REF_LW, dashes=REF_DASH, zorder=1)
    if kind == "diagonal":
        ax.plot([0, 1.15], [0, 1.15], **ref)
    elif kind == "unity":
        ax.axhline(1.0, **ref)
    else:
        ax.axhline(1.10, **ref)


def style(ax, ylabel, ylim, yticks, xkey=None, xlabel=None):
    if xkey:
        ax.set_xscale("log")                                  # [C46]
        ax.set_xlim(*X_BW_LIM)
        ax.set_xticks(X_BW_TICKS)
        ax.set_xticklabels(X_BW_LABELS)
        ax.xaxis.set_minor_locator(NullLocator())             # [C47]
        ax.xaxis.set_minor_formatter(NullFormatter())
        ax.set_xlabel(X_BW_TITLE, fontsize=FS_D_X_AXIS, color=INK)
    else:
        ax.set_xlim(*X_LIM)
        ax.set_xticks(X_TICKS)
        # Zero is "0", not "0.00" (2026-09-16).
        ax.set_xticklabels(["0" if t == 0 else f"{t:.2f}" for t in X_TICKS])
        ax.set_xlabel(xlabel or X_LOAD_TITLE, fontsize=FS_D_X_AXIS, color=INK)
    ax.set_ylim(*ylim)
    ax.set_yticks(yticks)
    ax.set_ylabel(ylabel, fontsize=FS_D_Y_AXIS, color=INK, labelpad=D_LABEL_PAD)
    ax.tick_params(axis="both", labelsize=FS_D_TICK)
    frame_axes_design(ax)


def legend_daylight(fig, ax, leg, pts, pad_pt=LEG_DAYLIGHT_PT):
    """Smallest gap in px between the legend box inflated by `pad_pt` and any
    drawn point or I-bar end (positive = daylight). [C45]
    """
    fig.canvas.draw()
    bb = leg.get_window_extent(fig.canvas.get_renderer())
    pad = pad_pt / 72.0 * fig.dpi
    worst = None
    for x, y, lo, hi, *_ in pts:
        for yy in (y, y - lo, y + hi):
            px, py = ax.transData.transform((x, yy))
            gap = max(bb.x0 - pad - px, px - (bb.x1 + pad),
                      bb.y0 - pad - py, py - (bb.y1 + pad))
            if worst is None or gap < worst:
                worst = gap
    return 1e9 if worst is None else worst


def report_ink_overflow(fig):
    over = ink_overflow(fig)
    if over:
        print(f"  WARNING: ink outside the canvas: {over}")


def save(fig, stem, annotate=None, foot=None, annotated_bottom=None):
    """<stem>.pdf and .png; with `annotate`, also <stem>_annotated.png with a
    title and a footnote (the clean files are written first)."""
    for ext in ("pdf", "png"):
        out = os.path.join(HERE, f"{stem}.{ext}")
        fig.savefig(out, **({"dpi": 300} if ext == "png" else {}))
        print(f"  wrote {out}")
    if annotate:
        fig.suptitle(annotate, fontsize=FS_D_INPLOT, color=INK, y=0.995)
        fig.text(0.5, 0.010, foot, ha="center", va="bottom",
                 fontsize=9.0, color=INK, wrap=True)
        fig.subplots_adjust(top=0.90, bottom=annotated_bottom)
        out = os.path.join(HERE, f"{stem}_annotated.png")
        fig.savefig(out, dpi=300)
        print(f"  wrote {out}")


def render(stem, panel, keys, labels, colours, marks, dashes, legend=True,
           annotate=None, legend_loc="upper left", legend_ncol=1,
           canvas_rows=0, unpaced_mark=True):
    """ONE panel, ONE file.

    canvas_rows > 0 gives the canvas the height of a `canvas_rows`-row legend
    strip (so a pair shares one height) but draws no strip. [C56]
    """
    P = PANELS[panel]
    ykey, norm, xkey = P["ykey"], P["norm"], P["xkey"]
    apply_paper_rc()
    if canvas_rows:
        fig_h = strip_canvas(canvas_rows)[0] * H_SCALE
    else:
        fig_h = FIG_H
    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    fig.subplots_adjust(right=RIGHT, bottom=FIRST_BOTTOM,
                        top=1 - D_TOP_PAD_IN / fig_h)
    data = load()

    draw_reference(ax, P["refline"])
    drawn, plotted = [], []
    for key, lab in zip(keys, labels):
        rows = data.get(key)
        if not rows:
            continue
        # No `U` on the bandwidth x: the unpaced cell has a real x there. [C57]
        pts = series(rows, ykey, norm_to_floor=norm, xkey=xkey)
        draw(ax, pts, colours[key], marks[key], dashes[key],
             label_unpaced=(xkey is None and unpaced_mark), iqr=P.get("iqr", True))
        plotted += pts
        drawn.append((key, lab))

    style(ax, P["ylabel"], P["ylim"], P["yticks"], xkey=xkey,
          xlabel=P.get("xlabel"))

    if legend and drawn:
        handles = [Line2D([], [], color=colours[k], marker=marks[k],
                          markersize=D_MS - 1.0, markeredgewidth=0.0,
                          linewidth=D_LW,
                          dashes=dashes[k] if dashes[k][0] else (1, 0),
                          label=lab) for k, lab in drawn]
        leg = ax.legend(handles=handles, loc=legend_loc, ncol=legend_ncol,
                        fontsize=FS_D_LEGEND, **{
                            k: v for k, v in P["legend_kw"].items()
                            if k != "fontsize"})
        frame_legend_design(leg)

    # Every margin is measured; twice, because moving the axes moves the labels. [C61]
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    fit_y_title(fig, ax)
    for _ in range(2):
        fit_left_margin(fig, ax)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    if canvas_rows:             # the pair's one box; the y title is taller than it [C73] [C75]
        set_margins_in(fig, **RSF_PAIR_MARGIN_IN)
        center_title_on_canvas(fig, ax, "y", pad_in=PAD_IN)
    report_ink_overflow(fig)
    if legend and drawn:
        gap = legend_daylight(fig, ax, leg, plotted)
        # Also measured along every drawn segment, reference line included. [C62]
        ink = axes_clearance(fig, ax)(
            [leg.get_window_extent(fig.canvas.get_renderer())]) * 72.0
        if gap <= 0.0 or ink < LEG_DAYLIGHT_PT:
            print(f"  WARNING: legend daylight {gap:.1f} px to the points and "
                  f"{ink:.2f} pt to the drawn ink -- short of the 6 pt rule, "
                  f"move it or tighten it, do NOT ship it")
        else:
            print(f"  legend daylight {gap:.1f} px (points), "
                  f"{ink:.2f} pt (ink)")

    save(fig, stem, annotate, ANNOT_FOOT, annotated_bottom=0.46)
    plt.close(fig)


def render_ceilings(stem, annotate=None):
    """Sheet (c): every calibration cell per working set.  A row with an
    accepted ceiling gets a big marker at it; a row without one gets its
    span. [C65]
    """
    apply_paper_rc()
    fig, ax = plt.subplots(figsize=(FIG_W, FIG_H))
    fig.subplots_adjust(right=RIGHT, bottom=FIRST_BOTTOM,
                        top=1 - D_TOP_PAD_IN / FIG_H)
    cells, ceil = load_cells(), load_ceilings()

    for ws in WS_ALL:
        pts = cells.get(ws, [])
        if not pts:
            continue
        col = COL.get(ws, C_UNSTABLE)
        for i, (m, _adm, _sp) in enumerate(sorted(pts)):
            dx = ((i % 5) - 2) * C_JITTER
            ax.plot([ws + dx], [m], marker=MARK.get(ws, "^"), markersize=C_CELL_MS,
                    markerfacecolor=col, markeredgecolor=col,
                    markeredgewidth=1.4, linestyle="none", zorder=4)
        lo, hi = min(p[0] for p in pts), max(p[0] for p in pts)
        if ws in ceil:
            c, _iqr = ceil[ws]
            ax.plot([ws], [c], marker=MARK[ws], markersize=D_MS + 2.0,
                    color=col, markeredgecolor=col, markeredgewidth=D_MEW,
                    zorder=6)
        else:
            ax.plot([ws, ws], [lo, hi], color=col, linewidth=D_LW + 0.6,
                    solid_capstyle="butt", zorder=3)
            for y in (lo, hi):
                ax.plot([ws - 0.7, ws + 0.7], [y, y], color=col,
                        linewidth=D_LW, zorder=3)
            ax.annotate("no stable\nceiling\n%.1fx" % (hi / lo),
                        (ws + 1.0, (lo * hi) ** 0.5),
                        fontsize=FS_D_INPLOT, color=col, va="center",
                        zorder=6)

    ax.set_yscale("log")
    ax.set_xlim(*C_XLIM)
    ax.set_xticks(list(WS_ALL))
    ax.set_ylim(*C_YLIM)
    ax.set_yticks(C_YTICKS)
    ax.set_yticklabels(C_YLABELS)
    ax.yaxis.set_minor_locator(NullLocator())
    ax.yaxis.set_minor_formatter(NullFormatter())
    ax.set_xlabel("Working Set (MB)", fontsize=FS_D_X_AXIS, color=INK)
    ax.set_ylabel("Ceiling (Mop/s)", fontsize=FS_D_Y_AXIS, color=INK,
                  labelpad=D_LABEL_PAD)
    ax.tick_params(axis="both", labelsize=FS_D_TICK)
    frame_axes_design(ax)

    for _ in range(2):
        fit_left_margin(fig, ax)
    report_ink_overflow(fig)
    save(fig, stem, annotate, CEIL_FOOT, annotated_bottom=0.40)
    plt.close(fig)


def main():
    # (a) and (b): the legend is on both, the paper sheet is b_p95. [C68]
    render("rsf_ws_bw_lat_a", "a", legend=True, **TREAT,
           annotate="rsf_ws_bw_lat (a) — delivered load vs own ceiling")
    render("rsf_ws_bw_lat_b", "b", legend=True, **TREAT,
           annotate="rsf_ws_bw_lat (b) — p50 vs delivered BW")
    # The PAPER sheet: legend upper left, no `U` (author 2026-09-17). [C69]
    render("rsf_ws_bw_lat_b_p95", "b_p95", legend=True, **TREAT_P95,
           legend_loc="upper left", legend_ncol=1, canvas_rows=3,
           unpaced_mark=False,
           annotate="rsf_ws_bw_lat (b-p95) — p95 tail vs own ceiling")
    # The three 28 MB controls on the same scales; legend lower right. [C70]
    render("rsf_ws_bw_lat_controls_a", "a", legend=True,
           legend_loc="lower right", **CONTROLS)
    # No legend on the controls_b sheets: read them with controls_a. [C71]
    render("rsf_ws_bw_lat_controls_b", "b", legend=False, **CONTROLS)
    render("rsf_ws_bw_lat_controls_b_p95", "b_p95", legend=False, **CONTROLS)
    render_ceilings("rsf_ws_bw_lat_c",
                    annotate="rsf_ws_bw_lat (c) — is there a ceiling at all?")


if __name__ == "__main__":
    main()
