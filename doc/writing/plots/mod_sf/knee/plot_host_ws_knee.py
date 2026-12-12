#!/usr/bin/env python3
"""Paper figure: host working-set knee vs the device 256 KiB RdShared hit-loop.

Slot (a) of the snoop-filter float (`fig:chara-sf`).  Design canvas, two y
axes that share one grid: device latency (left, ns, red, solid) and device
bandwidth (right, GB/s, blue, dashed) against the host's per-core working set.
The x axis is broken between 0 and 1.5 MB/core; one "0" sits at the corner.
A dash-dotted vertical marks the SF size (3.125 MB/core).  A hollow marker is
a rung where the paced host could not deliver its offered load.

Contract: implementation_plan.md sections 4 and 5.  Reads ONLY the frozen
data/ (extract_host_ws_knee_data.py owns the reduction from log/), and
regenerates the caption block inside caption.md from the plotted values.

Output:  host_ws_knee.{png,pdf}, caption.md (paper render only)
Run:     python3 plot_host_ws_knee.py [--source S] [--ctrl-ladder L]
         [--out-dir D] [--stem NAME] [--data-dir D]

Fails loudly on: fewer than 13 valid points; a valid point with fewer than 3
reps; the knee recomputed from data/ disagreeing with provenance. [C1]
"""
import csv
import json
import os
import sys
import textwrap

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D
from matplotlib.patches import Rectangle

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, "..", "..", "..", "..", "..")
DATA = os.path.join(HERE, "data")
MIB = 2 ** 20

sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))   # doc/writing/plots
from paperstyle import (apply_paper_rc, frame_axes,  # noqa: E402
                        fit_left_margin, LEGEND_KW, INK, GRID,
                        GRID_DASH, FIG_W_DESIGN,
                        D_XTICK_PAD, D_YTICK_PAD, fit_bottom_margin,
                        fit_right_margin, fit_y_title,
                        D_DATA_LW, D_MARKER_SIZE, D_MARKER_EDGE_LW,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS,
                        FS_D_LEGEND, FS_D_INPLOT, D_LABEL_PAD)

# The knee rule lives in the experiment's own analyzer (one copy, shared with
# the extract script). [C4]
sys.path.insert(0, os.path.join(REPO, "python", "experiments", "sf_cliff_two_sided"))
from plot_host_ws_knee import knee_latency, knee_bw  # noqa: E402

# ── data sources: a new run is frozen into NEW files [C2]
SOURCES = {
    "unpaced_20260814": ("host_ws_knee.csv", "provenance.json"),
    "paced": ("host_ws_knee_paced.csv", "provenance_paced.json"),
}
DEFAULT_SOURCE = "paced"      # the paced freeze since 2026-09-12 [C3]
PACED_CTRL_CSV = "host_ws_knee_paced_ctrl.csv"
# Read (not drawn) by the 2026-08-14 caption and its drift guard. [C6]
MODEL_CSV = os.path.join(HERE, "data", "model_loop.csv")
MODEL_PASSIVE_CSV = os.path.join(HERE, "data", "model_loop_passive.csv")
MISS_COL = "h2d_lat_per_op_mean"   # the HMC miss rate: `lat` rows only [C14]

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── colours (a subset of ws_residency's set) [C5]
C_LAT = "#924239"      # red  -- serialized hit latency
C_BW = "#236292"       # blue -- open-loop hit bandwidth

# ── canvas [C7]
FIG_W = FIG_W_DESIGN
FIG_H = 3.45           # compact height shared with knee_counters (3.20 + 0.25 on 2026-09-16)
# First-guess margins in inches; bottom, left and right are then measured. [C10]
TOP_IN = 0.15
RIGHT = 0.881
BOTTOM_IN = 0.69
PAD_IN = 0.06          # canvas edge -> outermost ink

# ── type: the design-canvas set [C8]
FS_X_TICK = FS_D_TICK
FS_Y_TICK = FS_D_TICK
FS_X_AXIS = FS_D_X_AXIS
FS_Y_AXIS = FS_D_Y_AXIS
FS_LEG = FS_D_LEGEND
FS_LABEL = FS_D_INPLOT   # in-plot labels (only the SF Size name)

# ── design-canvas frame weights (Figure 3's) [C9]
SPINE_LW_D = 1.8
TICK_LW_D = 1.4
GRID_LW_D = 0.8

# ── x axis: broken between 0 and 1.5 MB/core [C11]
X_BROKEN = True
X_LIM = (1.20, 4.05) if X_BROKEN else (0.0, 4.05)
X_TICKS = ([1.5, 2.0, 2.5, 3.0, 3.5, 4.0] if X_BROKEN
           else [0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0])
# Every tick keeps its mark; only these carry a number (2026-09-16).
X_TICK_LABELED = (1.5, 2.5, 3.5) if X_BROKEN else (1.0, 2.0, 3.0, 4.0)
X_BREAK = 1.35                # where the zigzag cuts the bottom spine
X_MIN_DRAWN = 1.5             # rungs below this are loaded and checked, not drawn [C12]
X_TITLE = "Per-Core Working Set (MB/core)"   # [C28]

# ── y axes: both from 0, grids that coincide (100 ns = 10 GB/s) [C13]
Y_LIM_LAT = (0, 400)
Y_TICKS_LAT = [0, 100, 200, 300, 400]
Y_LIM_BW = (0, 40)
Y_TICKS_BW = [0, 10, 20, 30, 40]
Y_TITLE = "Latency (ns)"
SEC_TITLE = "Achieved BW (GB/s)"             # [C16]

# ── the SF Size reference: (line MB/core, label, (x, y) anchor, ha) [C17]
CAP_REFS = [
    (3.125, "SF Size",          (3.065, 38.0), "right"),
]
REF_LW = 3.2              # 1.8 until 2026-09-17 (author: dashed line too thin) [C18]
REF_DASHES = (7.0, 2.4, 1.8, 2.4)            # dash-dot: never mistaken for a grid line
C_REF_LINE = "#5a5a5a"

# ── data lines ──────────────────────────────────────────────────────────────
DATA_LW_LAT = 1.2 * D_DATA_LW  # the latency line is the figure's message
DATA_LW_BW = D_DATA_LW
DATA_DASH_BW = (5, 2)          # identity is not colour alone
MARKER_MS = D_MARKER_SIZE / 1.3  # one step under the family marker (2026-09-16 night)
MARKER_MEW = D_MARKER_EDGE_LW
HOLLOW_MEW = 1.6               # edge width of a hollow (saturated) marker

# ── legend: upper left, two rows [C35]
LEGEND_PACK = dict(handlelength=0.8, handletextpad=0.25, labelspacing=0.10,
                   borderpad=0.10)

# ── the annotated render (not emitted since 2026-08-20; draw(..., True) still works) [C20] [C21]
TITLE_TEXT = "Host working-set knee vs the 256 KB hit-loop"
FOOTNOTE_PARAS = [
    "Host antagonist: 32 physical cores on the local socket (LS, where the device attaches), "
    "two SMT workers per core sharing one per-core prefix by reading "
    "even/odd cache lines; per-core prefix walk over dram:1, PAs disjoint "
    "from the device window (manifest).",
    "Device victim: 256 KB RdShared hit-loop, single AXI request port, "
    "4096 lines; latency cells are serialized (each op waits for its "
    "completion), bandwidth cells are open-loop, both FPGA-frame-timed. "
    "Ladder: 13 points, 1 to 4 MB/core in 256 KB steps, 5 reps, 7 s "
    "warmup per W; the figure draws the 11 rungs from 1.5 MB/core, and "
    "the x axis is broken between 0 and 1.5.",
    "Knee rule (baseline W <= 2 MB, threshold max(5 ns, 3 sigma), two "
    "consecutive points): 3.5 MB/core; bandwidth has no knee.",
]
FOOTNOTE_WRAP = 92            # Figure 3's, for the 6.6 in canvas
FOOT_TS = 8.5                 # Figure 3's
TITLE_TS = 12.0               # Figure 3's


# ════ data ═══════════════════════════════════════════════════════════════════

def _check_grid_alignment():
    """Fail unless the two y grids land on the same rows (a tick that does not
    coincide draws an extra or a thicker grid line). [C23]
    """
    def fracs(lim, ticks):
        lo, hi = lim
        return [(t - lo) / (hi - lo) for t in ticks]

    fl, fr = fracs(Y_LIM_LAT, Y_TICKS_LAT), fracs(Y_LIM_BW, Y_TICKS_BW)
    if len(fl) != len(fr) or max(abs(a - b) for a, b in zip(fl, fr)) > 1e-9:
        sys.exit("the two y grids do not coincide: latency ticks at %s, "
                 "bandwidth ticks at %s (axes fractions)" % (fl, fr))


def load_data(source=None, ctrl_ladder=None, data_dir=None):
    """(points, provenance section) of one ladder (the main ladder, or one
    paced control ladder). [C24]
    """
    source = source or DEFAULT_SOURCE
    data_dir = data_dir or DATA
    if ctrl_ladder:
        csv_name, prov_name = PACED_CTRL_CSV, SOURCES["paced"][1]
    else:
        csv_name, prov_name = SOURCES[source]
    with open(os.path.join(data_dir, csv_name), newline="") as f:
        rows = list(csv.DictReader(f))
    with open(os.path.join(data_dir, prov_name)) as f:
        prov = json.load(f)
    if ctrl_ladder:
        rows = [r for r in rows if r["ladder"] == ctrl_ladder]
        if not rows or ctrl_ladder not in prov.get("ctrl", {}):
            sys.exit("no control ladder %r in data/%s" % (ctrl_ladder, csv_name))
        prov = prov["ctrl"][ctrl_ladder]
    elif "main" in prov:
        prov = prov["main"]
    pts = []
    for r in rows:
        p = {k: r[k] for k in r}
        p["host_ws_bytes"] = int(r["host_ws_bytes"])
        p["host_ws_mib"] = float(r["host_ws_mib"])
        p["n_lat"] = int(r["n_lat"])
        p["n_bw"] = int(r["n_bw"])
        p["valid"] = int(r["valid"])
        for k in ("latency_ns_mean", "latency_ns_median", "latency_ns_stdev",
                  "bw_gib_s_mean", "bw_gib_s_median", "bw_gib_s_stdev",
                  "h2d_lat_per_op_mean", "h2d_lat_per_op_min",
                  "h2d_lat_per_op_max", "h2d_bw_per_op_mean",
                  "host_gib_s_mean", "latency_vs_solo"):
            p[k] = float(r[k])
        # schema-2 ladders only; 0 / nan elsewhere, so an unpaced point is
        # never drawn hollow.
        p["n_saturated"] = int(r["n_saturated"]) if r.get("n_saturated") else 0
        p["n_rate_ok"] = int(r["n_rate_ok"]) if r.get("n_rate_ok") else 0
        for k in ("host_rate_ratio_min", "host_rate_ratio_max"):
            p[k] = float(r[k]) if r.get(k) else float("nan")
        pts.append(p)
    return pts, prov


def check(pts, prov):
    """Plan 5's loud failures, as far as the frozen data can see them."""
    valid = [p for p in pts if p["valid"]]
    if len(valid) < 13:
        sys.exit("only %d valid W points in data/host_ws_knee.csv, need >= 13"
                 % len(valid))
    short = [p["host_ws_mib"] for p in valid if p["n_lat"] < 3 or p["n_bw"] < 3]
    if short:
        sys.exit("valid point(s) with < 3 reps in data: %s" % short)

    # Re-assert the provenance row counts, so a hand-edited file cannot slip through.
    if prov.get("row_counts", {}).get("w_points") != len(pts) or \
            prov.get("row_counts", {}).get("valid_points") != len(valid):
        sys.exit("provenance row counts disagree with data/host_ws_knee.csv")

    # Knee recomputed from the frozen means must equal the provenance knee.
    knee_lat_bytes, _ = knee_latency(valid, 2 * MIB)
    knee_bw_bytes, _ = knee_bw(valid, 2 * MIB)
    pk = prov.get("knee", {})
    if knee_lat_bytes != pk.get("latency_bytes") or \
            knee_bw_bytes != pk.get("bw_bytes"):
        sys.exit("knee recomputed from data %s disagrees with provenance %s"
                 % ((knee_lat_bytes, knee_bw_bytes),
                    (pk.get("latency_bytes"), pk.get("bw_bytes"))))


def load_model():
    """The frozen loop-model curve (data/model_loop.csv), sorted by x. [C25]"""
    rows = []
    with open(MODEL_CSV) as f:
        for r in csv.DictReader(f):
            rows.append({k: float(v) if k != "drive" else v
                         for k, v in r.items()})
    if not rows:
        sys.exit("data/model_loop.csv is empty")
    return sorted(rows, key=lambda r: r["mb_per_core"])


def load_model_passive():
    """The independent, cross-experiment model curve (drive = passive). [C26]"""
    rows = []
    with open(MODEL_PASSIVE_CSV) as f:
        for r in csv.DictReader(f):
            if r["drive"] != "passive":
                sys.exit("model_loop_passive.csv row with drive != passive")
            rows.append({k: float(v) if k != "drive" else v
                         for k, v in r.items()})
    rows.sort(key=lambda r: r["mb_per_core"])
    if not rows or rows[0]["mb_per_core"] < 1.0 or rows[-1]["mb_per_core"] > 4.0:
        sys.exit("model_loop_passive.csv x range looks wrong")
    return rows


def check_model(model, pts):
    p = by_mib(pts)
    for m in model:
        q = p.get(m["mb_per_core"])
        if q is None:
            sys.exit("model rung %.2f MB/core is not a figure rung"
                     % m["mb_per_core"])
        if abs(m["measured_miss_frac"] - q[MISS_COL]) > 1e-12:
            sys.exit("model_loop.csv was generated from a different "
                     "host_ws_knee.csv (miss %.6g != %.6g at %.2f) — re-run "
                     "python/models/sf_contention/simulate_loop.py --drive "
                     "h2d --out data/model_loop.csv"
                     % (m["measured_miss_frac"], q[MISS_COL],
                        m["mb_per_core"]))
        if abs(m["measured_latency_ns"] - q["latency_ns_mean"]) > 1e-9:
            sys.exit("model_loop.csv latency column disagrees with "
                     "host_ws_knee.csv at %.2f" % m["mb_per_core"])


def damage_slopes(pts, prov):
    """(lat - solo) / h2d_lat at the damage steps (latency_vs_solo > 1.02),
    for the caption and the slope audit."""
    solo = prov["solo"]["solo_latency_ns_median"]
    out = {}
    for p in pts:
        if p["valid"] and p["latency_vs_solo"] > 1.02 and \
                p["h2d_lat_per_op_mean"] > 0:
            out[p["host_ws_mib"]] = ((p["latency_ns_mean"] - solo)
                                     / p["h2d_lat_per_op_mean"])
    return solo, out


# ════ drawing ════════════════════════════════════════════════════════════════

def style_axes(ax, sec):
    """Ticks, tick labels, titles; the single corner "0" names both axes. [C29]"""
    ax.set_xlim(*X_LIM)
    ax.set_xticks(X_TICKS)
    ax.set_xticklabels(["%g" % t if t in X_TICK_LABELED else ""
                        for t in X_TICKS])
    ax.tick_params(axis="x", labelsize=FS_X_TICK)
    ax.set_xlabel(X_TITLE, fontsize=FS_X_AXIS, labelpad=D_LABEL_PAD)
    ax.set_ylim(*Y_LIM_LAT)
    ax.set_yticks(Y_TICKS_LAT)
    ax.set_yticklabels(["" if t == 0 else "%d" % t for t in Y_TICKS_LAT],
                       fontsize=FS_Y_TICK)
    ax.annotate("0", xy=(0, 0), xycoords="axes fraction",
                xytext=(-D_YTICK_PAD, -D_XTICK_PAD),   # the design pads (2026-09-16)
                textcoords="offset points", ha="right", va="top",
                fontsize=FS_Y_TICK, color=INK, annotation_clip=False)
    sec.set_ylim(*Y_LIM_BW)
    sec.set_yticks(Y_TICKS_BW)
    sec.set_yticklabels(["%d" % t for t in Y_TICKS_BW], fontsize=FS_Y_TICK)
    # [C30]
    ax.set_ylabel(Y_TITLE, fontsize=FS_Y_AXIS, color=INK, labelpad=D_LABEL_PAD)
    sec.set_ylabel(SEC_TITLE, fontsize=FS_Y_AXIS, color=INK, labelpad=D_LABEL_PAD)


def draw_curves(ax, sec, shown):
    """Latency on the left axis, bandwidth on the right; hollow markers on
    saturated rungs.  Returns the two lines. [C31]
    """
    xs = [p["host_ws_mib"] for p in shown]
    lat = [p["latency_ns_mean"] for p in shown]
    bw = [p["bw_gib_s_mean"] for p in shown]
    hol = [p["n_saturated"] > 0 for p in shown]
    filled = [i for i, h in enumerate(hol) if not h]
    ln_lat, = ax.plot(xs, lat, color=C_LAT, marker="o", ms=MARKER_MS,
                      mew=MARKER_MEW, mec=C_LAT, lw=DATA_LW_LAT, ls="-",
                      zorder=4, markevery=filled)
    ln_bw, = sec.plot(xs, bw, color=C_BW, marker="s", ms=MARKER_MS,
                      mew=MARKER_MEW, mec=C_BW, lw=DATA_LW_BW,
                      dashes=DATA_DASH_BW, zorder=4, markevery=filled)
    if any(hol):
        for owner, ys, mk, ms, col, z in ((ax, lat, "o", MARKER_MS, C_LAT, 4.5),
                                          (sec, bw, "s", MARKER_MS, C_BW, 4.5)):
            owner.plot([x for x, h in zip(xs, hol) if h],
                       [y for y, h in zip(ys, hol) if h], ls="none",
                       marker=mk, ms=ms, mew=HOLLOW_MEW, mec=col, mfc="white",
                       zorder=z)
    return ln_lat, ln_bw


def draw_references(ax):
    """The SF Size line and its label (in the line's own colour, on a white
    patch so no grid line crosses it).  Returns the label texts. [C32] [C33]
    """
    cap_texts = [
        ax.text(xy[0], xy[1], label, ha=ha, va="center", fontsize=FS_LABEL,
                color=C_REF_LINE, zorder=8,
                bbox=dict(facecolor="white", edgecolor="none", pad=1.0))
        for _, label, xy, ha in CAP_REFS
    ]
    for x, _, _, _ in CAP_REFS:
        ax.axvline(x, color=C_REF_LINE, lw=REF_LW, dashes=REF_DASHES,
                   zorder=2)
    return cap_texts


def add_legend(ax):
    handles = [
        Line2D([], [], color=C_LAT, marker="o", ms=MARKER_MS - 1.0,
               mew=MARKER_MEW, mec=C_LAT, lw=DATA_LW_LAT, ls="-",
               label="Latency"),
        Line2D([], [], color=C_BW, marker="s", ms=MARKER_MS - 1.0,
               mew=MARKER_MEW, mec=C_BW, lw=DATA_LW_BW,
               dashes=DATA_DASH_BW, label="Bandwidth"),
    ]
    leg = ax.legend(handles=handles, fontsize=FS_LEG, ncol=1, loc="upper left",
                    **LEGEND_PACK, **dict(LEGEND_KW, borderaxespad=0.0))
    leg.get_frame().set_linewidth(1.2)
    leg.set_zorder(10)
    return leg


def fit_layout(fig, ax, sec):
    """Measured margins on every side; a rotated title that overhangs its box
    breaks before its unit. [C36]
    """
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    fit_y_title(fig, ax)
    fit_y_title(fig, sec, axis=sec.yaxis)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_right_margin(fig, sec, pad_in=PAD_IN)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)


def draw(out_path, annotated, pts, prov, solo, slopes):
    foot_lines = []
    for para in FOOTNOTE_PARAS:
        foot_lines.extend(textwrap.wrap(para, width=FOOTNOTE_WRAP))
    foot_h = (len(foot_lines) * FOOT_TS * 1.45 / 72.0 + 0.16) if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    fig_h = FIG_H + foot_h + title_h

    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    sec = ax.twinx()
    # Two bands, bottom up: the x tick row + x title, then the box. [C27]
    axis_bot = (foot_h + BOTTOM_IN) / fig_h
    axis_top = 1 - (title_h + TOP_IN) / fig_h
    fig.subplots_adjust(top=axis_top, right=RIGHT, bottom=axis_bot)

    style_axes(ax, sec)
    ln_lat, ln_bw = draw_curves(ax, sec, drawn(pts))
    cap_texts = draw_references(ax)

    # Frame and ONE grid, drawn by the primary axes only. [C34]
    frame_axes(ax, grid_axis="both", secondary=(sec,))
    _design_weights(ax, sec, grid_primary=ax)
    leg = add_legend(ax)

    if annotated:
        fig.text(0.03, 1 - 0.02 / fig_h, TITLE_TEXT, fontsize=TITLE_TS,
                 color=INK, fontweight="semibold", ha="left", va="top")
        fig.text(0.03, 0.012, "\n".join(foot_lines), fontsize=FOOT_TS,
                 color="#555555", ha="left", va="bottom", linespacing=1.45)
    fit_layout(fig, ax, sec)
    if not annotated:
        # The clean render is the paper one: the canvas is the contract.
        assert (round(fig.get_figwidth(), 4), round(fig.get_figheight(), 4)) \
            == (FIG_W_DESIGN, FIG_H), \
            "canvas %.4f x %.4f in != the frozen %.4f x %.4f in" \
            % (fig.get_figwidth(), fig.get_figheight(),
               FIG_W_DESIGN, FIG_H)

    if X_BROKEN:
        _x_break_marks(fig, ax)
    for owner in (ax, sec):
        _fit_ylabel_top(fig, owner)
    _check_label_clearance(fig, ax, cap_texts, leg, (ln_lat, ln_bw),
                           os.path.basename(out_path))
    fig.savefig(out_path, dpi=300)
    plt.close(fig)
    print("wrote %s" % out_path)


def _fit_ylabel_top(fig, owner, pad_in=PAD_IN):
    """Shift a rotated y title DOWN until its top keeps pad_in from the canvas
    top (the words are fixed and the canvas is frozen). [C37]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    label = owner.yaxis.label
    over = (label.get_window_extent(r).y1
            - (fig.get_figheight() - pad_in) * fig.dpi)
    if over <= 0:
        return
    x, y = label.get_position()
    label.set_position((x, y - over / owner.get_window_extent(r).height))


def _check_label_clearance(fig, ax, texts, leg, curves, tag):
    """Print every in-plot label's box; exit if one leaves the axes, touches
    another label or the legend, or sits on a plotted curve (curves are
    sampled along their segments). [C38]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    inv = ax.transData.inverted()

    def px_box(artist):
        bb = artist.get_window_extent(r)
        return bb.x0, bb.x1, bb.y0, bb.y1

    def as_data(px):
        (x0, y0), (x1, y1) = inv.transform([(px[0], px[2]), (px[1], px[3])])
        return x0, x1, y0, y1

    # Everything is compared in DISPLAY pixels. [C39]
    boxes = []
    for t in texts:
        px = px_box(t)
        d = as_data(px)
        boxes.append((t.get_text(), px))
        print("  %-26s cap  %-17s x %5.2f-%5.2f MB  y %3.0f-%3.0f ns"
              % (tag, '"%s"' % t.get_text(), d[0], d[1], d[2], d[3]))
    lpx = px_box(leg)
    ld = as_data(lpx)
    print("  %-26s legend%18s x %5.2f-%5.2f MB  y %3.0f-%3.0f ns"
          % (tag, "", ld[0], ld[1], ld[2], ld[3]))

    def overlaps(a, b):
        return not (a[1] <= b[0] or b[1] <= a[0]      # x disjoint
                    or a[3] <= b[2] or b[3] <= a[2])  # y disjoint

    # Every curve, resampled in display pixels (~1 px apart). [C40]
    SUBDIV = 400
    samples = []
    for ln in curves:
        pts_px = ln.get_transform().transform(ln.get_xydata())
        for (ax0, ay0), (ax1, ay1) in zip(pts_px[:-1], pts_px[1:]):
            for k in range(SUBDIV + 1):
                f = k / float(SUBDIV)
                samples.append((ax0 + f * (ax1 - ax0), ay0 + f * (ay1 - ay0)))

    for i, (name, px) in enumerate(boxes):
        d = as_data(px)
        if not (X_LIM[0] <= d[0] and d[1] <= X_LIM[1]):
            sys.exit("%s: label %r runs off the x range (%.2f-%.2f MB)"
                     % (tag, name, d[0], d[1]))
        if not (Y_LIM_LAT[0] <= d[2] and d[3] <= Y_LIM_LAT[1]):
            sys.exit("%s: label %r runs off the y range (%.0f-%.0f ns)"
                     % (tag, name, d[2], d[3]))
        if overlaps(px, lpx):
            sys.exit("%s: label %r overlaps the legend" % (tag, name))
        for other, opx in boxes[i + 1:]:
            if overlaps(px, opx):
                sys.exit("%s: labels %r and %r overlap" % (tag, name, other))
        for sx, sy in samples:
            if px[0] <= sx <= px[1] and px[2] <= sy <= px[3]:
                sys.exit("%s: label %r sits on a plotted curve (at %.2f MB)"
                         % (tag, name, ax.transData.inverted()
                            .transform((sx, sy))[0]))


def _design_weights(*axes, grid_primary=None):
    """Design-canvas spine and tick widths over frame_axes()'s print ones, and
    the one grid, on grid_primary only. [C42]
    """
    for a in axes:
        for sp in a.spines.values():
            if sp.get_visible():
                sp.set_linewidth(SPINE_LW_D)
        a.tick_params(which="both", width=TICK_LW_D)
    grid_primary.grid(True, color=GRID, linestyle=GRID_DASH,
                      linewidth=GRID_LW_D, zorder=0)


def _x_break_marks(fig, ax):
    """The x axis's break: one zigzag on the BOTTOM spine at X_BREAK.  Must run
    after the margin fits (it reads the axes' final position). [C43]
    """
    pos = ax.get_position()
    fx = pos.x0 + ((X_BREAK - X_LIM[0]) / (X_LIM[1] - X_LIM[0])) * pos.width
    _zigzag_h(fig, fx, pos.y0)


def _zigzag_h(fig, x, y):
    """One break mark centred on a horizontal spine at (x, y), figure
    coordinates: a white rectangle cuts the spine, a zigzag draws over it. [C44]
    """
    fx, fy = 1.0 / fig.get_figwidth(), 1.0 / fig.get_figheight()
    fig.add_artist(Rectangle((x - 0.065 * fx, y - 0.034 * fy),
                             0.130 * fx, 0.068 * fy,
                             facecolor=fig.get_facecolor(), edgecolor="none",
                             transform=fig.transFigure, zorder=9))
    zx = [x - 0.065 * fx, x - 0.020 * fx, x + 0.020 * fx, x + 0.065 * fx]
    zy = [y + 0.030 * fy, y - 0.030 * fy, y + 0.030 * fy, y - 0.030 * fy]
    fig.add_artist(Line2D(zx, zy, transform=fig.transFigure, color=INK,
                          lw=SPINE_LW_D, zorder=10, solid_capstyle="round"))


# ════ caption.md ═════════════════════════════════════════════════════════════
CAPTION_BEGIN = "<!-- CAPTION-GENERATED:BEGIN -->"
CAPTION_END = "<!-- CAPTION-GENERATED:END -->"

CAPTION_HEADER = """# Figure: host_ws_knee — caption draft

LaTeX source for `\\caption{}`.
One sentence per source line, per the repo's paper-writing rule.
Use `host_ws_knee.pdf`; the title and the method footnote below are what the
retired `_annotated.png` render used to carry on the canvas (PNG + PDF only
since 2026-08-20).

Single-column, drawn on Figure 3's DESIGN canvas: 6.6 x 3.55 in, included
at `\\columnwidth`, so LaTeX shrinks it by 3.335/6.6 = 0.505 and the 20-22 pt
type prints at 10.1-11.1 pt (user 2026-08-14: same size and type as
`ws_residency`).  The dual y axis is this figure's contract
(implementation_plan.md s4).
v2-v9 drew both y axes BROKEN (100-410 ns and 22-28 GB/s in the box, a
0-anchor stub strip below it, a zigzag inside each omitted span); v10
(2026-08-19, user-directed) removed all of that.
Both y axes now start at 0 and run in true proportion, 0-400 ns and
0-40 GB/s, and the box closes on its own bottom spine again.
v11 (same day, user-directed) starts the X axis at 0 as well: the left
spine is x = 0, a zigzag on the bottom spine marks the omitted 0-1.5 span,
and the ladder runs 1.5 to 4.0 MB/core.
The two rungs below 1.5 are dropped from the drawing; they are still in
data/ and still gated by check().
There is ONE "0", set diagonally at the origin corner in the y tick-label
column and the x tick-label row, because both axes' zeros are the same
point.
The two y grids are still made to coincide (5 GB/s is exactly as tall as
50 ns), so every grid row carries one line, not two.
Units are labels-only (GiB/MiB values labelled GB/MB; see log.md v2).
v9 (2026-08-19, user-directed) cut the figure to TWO drawn series and ONE
reference: the green miss-rate curve and its 0-100 % scale, the gray loop
model, the two reference curves, the three per-cent call-outs and the L1/L2
and L1/L2+LLC verticals are all gone.  The y titles are "Latency (ns)" and
"Achieved BW (GB/s)" (the abbreviation is what puts the unit back on one
line), and the x title is "Per-Core Working Set (MB/core)".

{begin}

## Notes for the prose that cites this figure

- The figure is a **staircase** claim, not a knee claim.  The knee rule
  (baseline + max(5 ns, 3 sigma) for two consecutive points) reports
  3.5 MB/core, but the honest shape is: immune to 2.5, bump at 2.75,
  relax at 3.0-3.25, second bump at 3.5, wall at 3.75-4.0.
- Bandwidth has no knee — do not write one.  The 22-28 GB/s window (0
  anchor at the bottom of the stub strip, zigzag break for the omitted
  0-22) is the design that says it: the window is 6.2 GB/s wide and the
  line moves 0.12 GB/s across the whole ladder.  The floor is 22 rather
  than 20 so the flat line sits low in the box, clear of the legend.
- Mechanism decomposition is **open** (host_ws_knee.md s4): not the host's
  aggregate rate (flat 395-426 GiB/s across the damage zone), not the
  per-core L2-overflow fraction (smooth 27-50 % against a discrete damage).
  The damaging rungs also line up with the aggregate L2-overflow footprint
  bracketing the socket LLC (3.5/3.75/4.0 MB/core = 48/56/64 MB beyond L2
  across 32 cores), so do not claim this figure separates SF eviction rate
  from refill service time or host LLC/DRAM queueing.
- **The SF line is a reference, not a crossing — measured on THIS rig
  (v6d).** The wall is on the L1/L2+LLC line; the SF line is never reached,
  because a core tracks only what it still holds (<= 2 MB) and 32 cores put
  <= 2 MB/CHA against a 3.125 MB/CHA boundary (25 ways x 2048 sets x
  64 B, measured per set on this rig — spr_pa_mapping_and_llc_sf_sharing.md
  s7.1d/s7.4f; the 3.0 MB/24-way number this figure carried through v12 was
  a capacity division and is superseded).  The capacity probe run to
  160 MB on this machine never cliffs (max drop 2.58 % vs a 1.09 % clflush
  control; SF_EVICTION slope 39 ev/MiB vs mnode2's 108069), so the
  2.75 MB/core bump is NOT the SF filling up.  A1 cliffs only because SNC
  puts a node's addresses on 16 CHAs instead of 32.  Full account:
  doc/opened_issues/local_sf_capacity_cross_rig.md.
- **The flat bandwidth line is not evidence that the device is unharmed.**
  The host's back-invalidation is a rate in TIME: at 4 MB/core the raw H2D
  counts are 1.36 M/s in the `lat` cells and 1.61 M/s in the `bw` cells, but
  the `bw` cells consume 395 Mops/s against 2.8, so the same damage divides
  into ~140x more ops (0.481 vs 0.0041 H2D/op).
- The slope denominator is `h2d_lat_per_op_mean`, computed from `mode=lat`
  rows only.  The table-level mixed mean (0.0085 at 2.75 MB/core, etc.) is
  diluted ~2x by the open-loop bw rows and must not be used for a slope.
- H2D counts bracket the whole cell (cold + warm + measured); the per-op
  slope divides the same bracketing out at every point (host_ws_knee.md s5).
  Treat the slope as a counted-H2D audit, not as a standalone price for
  back-invalidation.
- Evidence level: this project's own measurement, run
  `log/sf_cliff_two_sided/20260814_023231/D_host_ws_knee/`.
"""


def by_mib(pts):
    return {round(p["host_ws_mib"], 4): p for p in pts}


def drawn(pts):
    """The valid points the figure draws (x >= X_MIN_DRAWN), sorted: one
    definition for the curves and the caption. [C45]
    """
    return sorted((p for p in pts
                   if p["valid"] and p["host_ws_mib"] >= X_MIN_DRAWN),
                  key=lambda p: p["host_ws_mib"])


def caption_block(pts, prov, solo, slopes, model, model_passive):
    """The CAPTION-GENERATED block for the 2026-08-14 unpaced ladder."""
    p = by_mib(pts)
    m = {r["mb_per_core"]: r for r in model}
    # The passive model rung nearest the SF capacity reference. [C46]
    mp = min((r for r in model_passive if not r["e_is_floor"]),
             key=lambda r: abs(r["mb_per_core"] - 3.25))
    mp_x = mp["mb_per_core"]
    mp_missp = mp["sim_miss_frac"] * 100.0
    mp_dropp = mp["oneshot_drop"] * 100.0
    floor = p[2.5]["latency_ns_mean"]
    bump1 = p[2.75]["latency_ns_mean"]
    relax1, relax2 = p[3.0]["latency_ns_mean"], p[3.25]["latency_ns_mean"]
    bump2 = p[3.5]["latency_ns_mean"]
    wall1, wall2 = p[3.75]["latency_ns_mean"], p[4.0]["latency_ns_mean"]
    # The DRAWN set, so the caption cannot claim a rung the figure does not show. [C47]
    bw_lo = min(q["bw_gib_s_mean"] for q in drawn(pts))
    bw_hi = max(q["bw_gib_s_mean"] for q in drawn(pts))
    knee = prov["knee"]["latency_mib_core"]
    slope_lo, slope_hi = min(slopes.values()), max(slopes.values())

    latex = """```latex
\\begin{{figure}}[t]
  \\centering
  \\includegraphics[width=\\columnwidth]{{figures/host_ws_knee.pdf}}
  \\caption{{%
    Host working-set pressure hurts the device cache hit-loop as a staircase, not a ramp.
    The host antagonist runs on the 32 physical cores of the local socket (LS), and each core's two SMT workers share one active prefix by reading even/odd cache lines.
    The device victim is a 256\\,KB \\texttt{{RdShared}} hit-loop on \\texttt{{dram:1}}, a DCOH hit-loop when the host is idle.
    Both axes start at 0; the x axis is broken between 0 and 1.5\\,MB/core, and the run's two rungs below 1.5 are not drawn (they sit on the same {floor:.0f}\\,ns floor and the same {bw_hi:.2f}\\,GB/s as 1.5).
    Serialized latency holds the {floor:.0f}\\,ns hit floor through 2.5\\,MB/core, bumps to {bump1:.0f}\\,ns at 2.75, relaxes to {relax1:.0f} and {relax2:.0f}\\,ns at 3.0--3.25, bumps again to {bump2:.0f}\\,ns at 3.5, and jumps to {wall1:.0f} and {wall2:.0f}\\,ns at 3.75 and 4.0\\,MB/core.
    A knee rule (baseline plus max(5\\,ns, 3$\\sigma$) for two consecutive points) reports {knee}\\,MB/core.
    Across three runs of the identical ladder the knee is stable to one ladder step, 3.5--3.75\\,MB/core, while the fine structure between the rungs and the damage magnitude are not, so the knee is the quotable number and every damage multiple carries its run id.
    The dash-dotted vertical is the only reference drawn: the measured per-CHA capacity of the local snoop filter, 25 ways of 2048 sets = 3.125\\,MB, which is also the per-core share because this run has one CHA per core.
    %% evidence split: the 25 ways are a direct per-set measurement --- 25 congruent private-E lines fit a set and the 26th evicts, deterministically, on this rig and on its sibling host-2 (spr_pa_mapping_and_llc_sf_sharing.md s7.1d/s7.4f).
    The wall stands about 0.6\\,MB/core to the right of it, and that offset is the victim's own repair rather than spare capacity --- the loop re-reads all 4096 of its lines every 0.49\\,ms, so a back-invalidated line is reinstalled at one miss and the mean latency moves only once the eviction rate approaches the re-read rate.
    Open-loop bandwidth stays flat ({bw_hi:.2f} to {bw_lo:.2f}\\,GB/s), so this measurement has no bandwidth knee.
    The inferred HMC miss rate, counted as H2D requests per serialized operation, closely tracks the latency increase and is reported here without a separate curve.
    It reads {miss30:.1f}, {miss35:.1f}, {miss375:.1f} and {miss40:.1f}\\,\\% at 3.0, 3.5, 3.75 and 4.0\\,MB/core.
    The open-loop cells issue about 140$\\times$ more operations against the same wall-clock invalidation rate, so they miss on {miss40bw:.2f}\\,\\% of their operations at 4\\,MB/core, which is why the bandwidth curve does not move.
    Added serialized latency per counted H2D request is {slope_lo:.0f}--{slope_hi:.0f}\\,ns ({mode}-only rows), against 417\\,ns for one independently measured HMC miss.
    A discrete-event simulation of this same loop (4096 lines, one operation in flight, a 120\\,ns hit, a killed line re-fetched at 537\\,ns and thereby repaired), driven only by the eviction hazard a separate one-shot probe measured on unrepaired victims under the same pressure, closes the offset: at {mp_x:.2f}\\,MB/core that hazard kills {mp_dropp:.0f}\\,\\% of an unrepaired window within 5\\,s, yet the repaired loop is predicted to miss only {mp_missp:.3f}\\,\\% and measures {meas_at_mp:.3f}\\,\\%.
    %% evidence split: the 120/537 ns constants and the one-shot hazard are this project's own measurements (fine ladder, prefetchers off, contiguous 1 GiB buffer); nothing is fitted.
    Driven instead by this run's own counted H2D rate the same simulation reproduces the full latency staircase, including the {bump1:.0f}\\,ns bump at 2.75 ({model_bump1:.0f}\\,ns simulated) and undershooting only the wall ({model_wall2:.0f} vs {wall2:.0f}\\,ns at 4.0, fixed per-miss cost vs congestion); that arm is reported here, not drawn.
    The latency curve therefore carries no information beyond the miss rate: the staircase is the repair loop's arithmetic, which is why latency and miss rate rise together.
    This figure does not decide whether the rung is set by SF eviction rate, refill service time, or host LLC/DRAM queueing.
    Latency is serialized per device operation; bandwidth is an open-loop, hardware-frame rate.
  }}
  \\label{{fig:host-ws-knee}}
\\end{{figure}}
```"""
    latex = latex.format(floor=floor, bump1=bump1, relax1=relax1,
                         relax2=relax2, bump2=bump2, wall1=wall1,
                         wall2=wall2, bw_hi=bw_hi, bw_lo=bw_lo,
                         knee=knee, slope_lo=slope_lo, slope_hi=slope_hi,
                         miss30=p[3.0][MISS_COL] * 100.0,
                         miss35=p[3.5][MISS_COL] * 100.0,
                         miss375=p[3.75][MISS_COL] * 100.0,
                         miss40=p[4.0][MISS_COL] * 100.0,
                         miss40bw=p[4.0]["h2d_bw_per_op_mean"] * 100.0,
                         meas_at_mp=p[3.25][MISS_COL] * 100.0,
                         model_bump1=m[2.75]["sim_latency_ns"],
                         model_wall2=m[4.0]["sim_latency_ns"],
                         mp_x=mp_x, mp_missp=mp_missp, mp_dropp=mp_dropp,
                         mode="\\texttt{lat}")

    rows = ["| W/core | lat ns | bw GB/s | h2d lat/op | vs solo |",
            "|---|---|---|---|---|"]
    for q in drawn(pts):
        rows.append("| %.2f | %.1f | %.4f | %s | %.3f |"
                    % (q["host_ws_mib"], q["latency_ns_mean"],
                       q["bw_gib_s_mean"],
                       "0" if q["h2d_lat_per_op_mean"] < 1e-9
                       else "%.4f" % q["h2d_lat_per_op_mean"],
                       q["latency_vs_solo"]))
    rows.append("")
    rows.append("Solo baseline: %.1f ns median (%d lat reps), %.4f GB/s "
                "median (%d bw reps)."
                % (solo, prov["row_counts"]["solo_lat_reps"],
                   prov["solo"]["solo_bw_gib_s_median"],
                   prov["row_counts"]["solo_bw_reps"]))
    rows.append("Slope audit at the damage steps (dlat / h2d_lat, mode=lat "
                "rows only): %s ns per counted H2D request."
                % ", ".join("%.0f" % v for _, v in sorted(slopes.items())))
    return latex + "\n\n## Plotted values\n\n" + "\n".join(rows) + "\n"


def caption_block_paced(pts, prov, solo, slopes):
    """The CAPTION-GENERATED block for the PACED main ladder; every number is
    computed from data/ and provenance_paced.json. [C48]
    """
    p = by_mib(pts)
    shown = drawn(pts)
    R = prov["host_rate_gib_s_target"]
    hr = prov["host_rate"]
    spread = (hr["host_gib_s_spread"] - 1.0) * 100.0
    bw_lo = min(q["bw_gib_s_mean"] for q in shown)
    bw_hi = max(q["bw_gib_s_mean"] for q in shown)
    knee = prov["knee"]["latency_mib_core"]
    knee_s = ("reports %g\\,MB/core" % knee) if knee else "finds no knee"
    bw_knee = prov["knee"]["bw_bytes"]
    bw_s = ("so this measurement has no bandwidth knee" if bw_knee is None
            else "with a bandwidth knee at %g\\,MB/core" % (bw_knee / MIB))
    nsat = sum(1 for q in shown if q["n_saturated"] > 0)
    sat_s = ("No rung is saturated: the host delivered its offered load at "
             "every point, so every point is a fixed-rate measurement."
             if not nsat else
             "Hollow markers are the %d rungs where the host could not deliver "
             "its offered load (saturated); their latency is the host's own "
             "ceiling latency, queueing included." % nsat)
    slope_s = ("Added serialized latency per counted H2D request is "
               "%.0f--%.0f\\,ns (\\texttt{lat}-only rows), against 417\\,ns "
               "for one independently measured HMC miss."
               % (min(slopes.values()), max(slopes.values()))
               if len(slopes) >= 2 else
               "Fewer than two rungs rise above the floor, so no per-H2D "
               "slope is quoted.")
    lines = [
        "Device cache hit-loop latency and bandwidth against the host's per-core working set, with the host's offered load held fixed.",
        "The host antagonist runs on the 32 physical cores of the local socket (LS); each core's two SMT workers share one active prefix by reading even/odd cache lines, and the 64 workers are paced to a fixed offered load of %.0f\\,GB/s in aggregate (%.0f\\,GB/s per core) with their hardware prefetchers off." % (R, R / 32.0),
        "Across the %d rungs the host delivered %.1f--%.1f\\,GB/s, a %.1f\\,\\%% spread." % (prov["row_counts"]["w_points"], hr["host_gib_s_min"], hr["host_gib_s_max"], spread),
        "%% offered vs achieved: data/provenance_paced.json main.host_rate (every co cell of the ladder, cold+warm+measured bracket).",
        "The device victim is a 256\\,KB \\texttt{RdShared} hit-loop on \\texttt{dram:1}, a DCOH hit-loop when the host is idle.",
        "Both axes start at 0; the x axis is broken between 0 and 1.5\\,MB/core, and the run's two rungs below 1.5 are not drawn.",
        "Serialized latency reads %.0f, %.0f, %.0f, %.0f and %.0f\\,ns at 2.0, 3.0, 3.5, 3.75 and 4.0\\,MB/core, against a %.0f\\,ns solo floor." % (p[2.0]["latency_ns_mean"], p[3.0]["latency_ns_mean"], p[3.5]["latency_ns_mean"], p[3.75]["latency_ns_mean"], p[4.0]["latency_ns_mean"], solo),
        "A knee rule (baseline plus max(5\\,ns, 3$\\sigma$) for two consecutive points) %s." % knee_s,
        "The dash-dotted vertical is the only reference drawn: the measured per-CHA capacity of the local snoop filter, 25 ways of 2048 sets = 3.125\\,MB, which is also the per-core share because this run has one CHA per core.",
        "%% evidence split: the 25 ways are a direct per-set measurement --- 25 congruent private-E lines fit a set and the 26th evicts, deterministically, on this rig and on its sibling host-2 (spr_pa_mapping_and_llc_sf_sharing.md s7.1d/s7.4f).",
        "Open-loop bandwidth spans %.2f to %.2f\\,GB/s, %s." % (bw_hi, bw_lo, bw_s),
        "The inferred HMC miss rate, counted as H2D requests per serialized operation, closely tracks the latency increase and is reported here without a separate curve.",
        "It reads %.1f, %.1f, %.1f and %.1f\\,\\%% at 3.0, 3.5, 3.75 and 4.0\\,MB/core." % tuple(p[w][MISS_COL] * 100.0 for w in (3.0, 3.5, 3.75, 4.0)),
        slope_s,
        sat_s,
        "This figure does not decide whether the rung is set by SF eviction rate, refill service time, or host LLC/DRAM queueing.",
        "Latency is serialized per device operation; bandwidth is an open-loop, hardware-frame rate.",
        "%% the 2026-08-14 free-running figure (prefetchers on, no pacer) is archive_20260814_unpaced/; any old-vs-new sentence must cite this campaign's A1 ladder, not this one (spec 2026-09-11 blind spot 5).",
    ]
    latex = ("```latex\n\\begin{figure}[t]\n  \\centering\n"
             "  \\includegraphics[width=\\columnwidth]{figures/host_ws_knee.pdf}\n"
             "  \\caption{%\n"
             + "".join("    %s\n" % s for s in lines) +
             "  }\n  \\label{fig:host-ws-knee}\n\\end{figure}\n```")
    rows = ["| W/core | lat ns | bw GB/s | h2d lat/op | vs solo | host GB/s "
            "| rate ratio | n_sat |",
            "|---|---|---|---|---|---|---|---|"]
    for q in shown:
        rows.append("| %.2f | %.1f | %.4f | %s | %.3f | %.1f | %.3f-%.3f | %d |"
                    % (q["host_ws_mib"], q["latency_ns_mean"],
                       q["bw_gib_s_mean"],
                       "0" if q["h2d_lat_per_op_mean"] < 1e-9
                       else "%.4f" % q["h2d_lat_per_op_mean"],
                       q["latency_vs_solo"], q["host_gib_s_mean"],
                       q["host_rate_ratio_min"], q["host_rate_ratio_max"],
                       q["n_saturated"]))
    rows.append("")
    rows.append("Offered load: %.0f GB/s aggregate (64 workers), achieved "
                "%.1f-%.1f GB/s across the ladder (max/min %.3f); rate_ok "
                "%d, rate fail %d, saturated %d co cells."
                % (R, hr["host_gib_s_min"], hr["host_gib_s_max"],
                   hr["host_gib_s_spread"], hr["n_rate_ok"],
                   hr["n_rate_fail"], hr["n_saturated"]))
    rows.append("Solo baseline: %.1f ns median (%d lat reps), %.4f GB/s "
                "median (%d bw reps)."
                % (solo, prov["row_counts"]["solo_lat_reps"],
                   prov["solo"]["solo_bw_gib_s_median"],
                   prov["row_counts"]["solo_bw_reps"]))
    if slopes:
        rows.append("Slope audit at the damage steps (dlat / h2d_lat, "
                    "mode=lat rows only): %s ns per counted H2D request."
                    % ", ".join("%.0f" % v for _, v in sorted(slopes.items())))
    rows.append("Source: %s." % prov["source_csv"])
    return latex + "\n\n## Plotted values\n\n" + "\n".join(rows) + "\n"


def write_caption(pts, prov, solo, slopes, model, model_passive):
    block = (caption_block(pts, prov, solo, slopes, model, model_passive)
             if model is not None else
             caption_block_paced(pts, prov, solo, slopes))
    path = os.path.join(HERE, "caption.md")
    if os.path.isfile(path):
        with open(path) as f:
            text = f.read()
        if CAPTION_BEGIN not in text or CAPTION_END not in text:
            sys.exit("caption.md exists but has no %s/%s markers; refusing "
                     "to guess" % (CAPTION_BEGIN, CAPTION_END))
        head, _, tail = text.partition(CAPTION_BEGIN)
        _, _, tail = tail.partition(CAPTION_END)
        text = head + CAPTION_BEGIN + "\n" + block + CAPTION_END + tail
    else:
        # The template's {begin} seat is the whole block; .replace() so the
        # template may keep literal LaTeX braces (\\caption{} etc.).
        text = CAPTION_HEADER.replace(
            "{begin}", CAPTION_BEGIN + "\n" + block + CAPTION_END)
    with open(path, "w") as f:
        f.write(text)
    print("wrote %s" % os.path.relpath(path, REPO))

def main():
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", choices=sorted(SOURCES), default=DEFAULT_SOURCE,
                    help="which frozen ladder the main render draws")
    ap.add_argument("--ctrl-ladder", default=None,
                    help="draw one control ladder of the paced freeze (e.g. "
                         "paced_r96) as a REFERENCE_ONLY sibling")
    ap.add_argument("--out-dir", default=HERE)
    ap.add_argument("--stem", default=None)
    ap.add_argument("--data-dir", default=DATA,
                    help="read the frozen files from here (a candidate "
                         "freeze under log/); caption.md is then NOT written")
    a = ap.parse_args()

    _check_grid_alignment()
    pts, prov = load_data(a.source, a.ctrl_ladder, a.data_dir)
    stem = a.stem or ("host_ws_knee_%s" % a.ctrl_ladder.replace("paced_", "")
                      if a.ctrl_ladder else "host_ws_knee")
    # caption.md belongs to the paper render and nothing else.
    paper = (not a.ctrl_ladder and stem == "host_ws_knee"
             and os.path.abspath(a.out_dir) == os.path.abspath(HERE)
             and os.path.abspath(a.data_dir) == os.path.abspath(DATA))
    check(pts, prov)
    solo, slopes = damage_slopes(pts, prov)
    model = model_passive = None
    if a.source == "unpaced_20260814" and not a.ctrl_ladder:
        # The loop model was generated FROM the 2026-08-14 CSV; check_model()
        # would (correctly) refuse any other ladder.
        model = load_model()
        check_model(model, pts)
        model_passive = load_model_passive()
        if len(slopes) < 2:
            sys.exit("fewer than 2 damage steps in data — cannot audit the slope")
    # PNG + PDF only (2026-08-20); the annotated render is not emitted.
    os.makedirs(a.out_dir, exist_ok=True)
    for ext in ("png", "pdf"):
        draw(os.path.join(a.out_dir, "%s.%s" % (stem, ext)), False, pts, prov,
             solo, slopes)
    if paper:
        write_caption(pts, prov, solo, slopes, model, model_passive)


if __name__ == "__main__":
    apply_paper_rc()            # FIRST, before any Figure exists
    main()
