#!/usr/bin/env python3
"""Fig `rsf_bw_lat` -- median read latency against the RSF working set.

One design-canvas panel, one axes: x = Working Set (MB), y = latency (ns), one
line per requester path (colour + marker), p25/p75 I-bars.  A HOLLOW marker is
a rung where most cells could not deliver the offered load.  The bandwidth
half and the second y axis of the 2026-08-29 version are gone (2026-09-16).

Data:    data/ws_fixed_r128.csv (default source; extract_rsf_ws_bwlat.py owns
         the reduction from log/).
Output:  rsf_bw_lat.{pdf,png}
Canvas:  FIG_W_DESIGN x the height of a 3-row legend strip canvas, so it prints
         as tall as its pair rsf_ws_bw_lat_b_p95 (the key is inside the box).
Run:     python3 plot_rsf_bw_lat.py [--source S] [--stem NAME] [--out-dir D]
         [--data-dir D];  RSF_LEG="loc,ncol,fontsize,handlelength" overrides
         the legend. [C1]
"""

import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))                           # doc/writing/plots

import matplotlib
matplotlib.use("Agg")
from matplotlib.lines import Line2D                                # noqa: E402

from paperstyle import (apply_design_rc, new_figure,               # noqa: E402
                        frame_axes_design, frame_legend_design,
                        fit_left_margin, fit_bottom_margin, fit_right_margin,
                        check_ink_overflow, read_csv, LEGEND_KW, FIG_W_DESIGN,
                        D_DATA_LW, D_MARKER_SIZE, D_TOP_PAD_IN, FS_D_X_AXIS,
                        FS_D_Y_AXIS, FS_D_LEGEND, strip_canvas,
                        center_title_on_canvas, H_SCALE_RSF_PAIR,
                        RSF_PAIR_MARGIN_IN, set_margins_in)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
STEM = "rsf_bw_lat"          # LaTeX label for it: fig:rsf-bw-lat

# ── data sources: rev2 = two workloads; fixed_* = one offered load [C2]
SOURCES = {"rev2_unpaced": None,
           "fixed_r128": "ws_fixed_r128.csv",
           "fixed_r512": "ws_fixed_r512.csv"}
DEFAULT_SOURCE = "fixed_r128"   # flipped to the fixed-rate freeze 2026-09-12 [C3]

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── canvas ──────────────────────────────────────────────────────────────────
FIG_W = FIG_W_DESIGN
STRIP_ROWS = 3               # canvas height = a 3-row strip canvas, like the pair
H_SCALE = H_SCALE_RSF_PAIR   # ... times this: the pair prints 25 % shorter [C72]
PAD_IN = 0.06                # canvas edge -> outermost ink

# ── titles (frozen wording, 2026-08-29) [C4]
X_TITLE = "Working Set (MB)"
FS_Y_TITLE = FS_D_Y_AXIS     # [C5]

# ── the paths: colour, marker, legend name [C6]
STYLE = {
    "s0_s0dram": ("#1a5fa0", "o", "RS->RS DRAM"),   # not drawn: add to ORDER to draw
    "s0_s1dram": ("#c99418", "s", "RS->LS DRAM"),
    "s0_hdm":    ("#a83a2e", "D", "RS->HDM"),
    "s1_hdm":    ("#3d8f5c", "^", "LS->HDM"),
}
ORDER = ["s0_s1dram", "s0_hdm", "s1_hdm"]            # drawn, in legend order [C7]
LADDER = [1, 2, 4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 32]
ERR_LW = 1.2                 # I-bar line width
ERR_CAP = 3.0                # I-bar cap size
HOLLOW_MEW = 1.6             # edge width of a hollow (saturated) marker

# ── legend (inside the box, upper left) [C9] [C10] [C11] [C12] [C14]
LEG_HANDLE_PT = 15.0         # fixed handle length in points [C13]
LEG_IN_NCOL = int(os.environ.get("RSF_LEG_NCOL", "1"))
LEG_PACK = dict(handletextpad=0.3, labelspacing=0.15, borderpad=0.18,
                columnspacing=0.9)
# RSF_LEG="loc,ncol,fontsize,handlelength" draws a hand-placed legend instead.
LEG_LOC, LEG_NCOL, LEG_FS, LEG_HL = os.environ.get(
    "RSF_LEG", "center left,1,%g,1.8" % FS_D_LEGEND).split(",")
LEG_NCOL, LEG_FS, LEG_HL = int(LEG_NCOL), float(LEG_FS), float(LEG_HL)

# ── axes ────────────────────────────────────────────────────────────────────
X_LIM = (0.0, 33.0)          # the ladder is 1..32 MB; 33 gives the last
X_TICKS = [0, 8, 16, 24, 32]  # marker half a marker of air off the spine
# rev2: both axes shared one scale, top raised for the old legend. [C15]
Y_LIM = (0.0, 1150.0)
Y_TICKS = [0, 250, 500, 750]
# fixed sources: latency 0-800 (author, 2026-09-16); bandwidth is loaded, not drawn [C16]
FIX_LAT_LIM, FIX_LAT_TICKS = (0.0, 800.0), [0, 200, 400, 600, 800]
FIX_BW_LIM, FIX_BW_TICKS = (0.0, 70.0), [0, 20, 40, 60]
AXES = {
    "rev2_unpaced": {"lat": (Y_LIM, Y_TICKS, "Average Latency (ns)"),
                     "bw":  (Y_LIM, Y_TICKS)},
    "fixed_r128":   {"lat": (FIX_LAT_LIM, FIX_LAT_TICKS, "Median Latency (ns)"),
                     "bw":  (FIX_BW_LIM, FIX_BW_TICKS)},
    "fixed_r512":   {"lat": (FIX_LAT_LIM, FIX_LAT_TICKS, "Median Latency (ns)"),
                     "bw":  (FIX_BW_LIM, FIX_BW_TICKS)},
}
# The pool-split rungs are NOT marked on this canvas; caption.md names them. [C17]


# ════ data ═══════════════════════════════════════════════════════════════════

def read(name):
    return read_csv(os.path.join(DATA, name))


def series(rows, path):
    """{working set MB: (median, q1, q3)} for one path, sorted by x."""
    out = {}
    for r in rows:
        if r["path_id"] != path:
            continue
        out[int(r["ws_display_mb"])] = (float(r["median"]), float(r["q1"]),
                                        float(r["q3"]))
    return dict(sorted(out.items()))


def load_source(source):
    """(latency rows, bandwidth rows, hollow rungs, provenance note).  The
    rows carry the `median`/`q1`/`q3` columns draw_ladder() reads. [C26]
    """
    fname = SOURCES[source]
    if fname is None:
        prov = json.load(open(os.path.join(DATA, "provenance.json")))
        return (read("ws_latency.csv"), read("ws_bandwidth.csv"), frozenset(),
                "data from git %s, lowrate %.2f Mop/s"
                % (prov["git_sha"], prov["lowrate_ops_s"] / 1e6))
    rows = read(fname)

    def cut(r, pre):
        return {"path_id": r["path_id"], "ws_display_mb": r["ws_display_mb"],
                "median": r[pre + "_median"], "q1": r[pre + "_q1"],
                "q3": r[pre + "_q3"]}

    hollow = frozenset((r["path_id"], int(r["ws_display_mb"])) for r in rows
                       if 2 * int(r["n_saturated"]) > int(r["n"]))
    prov = json.load(open(os.path.join(DATA, "provenance_fixed.json")))
    run = next((x for x in prov["runs"] if x["file"] == fname), {})
    return ([cut(r, "p50") for r in rows], [cut(r, "bw") for r in rows],
            hollow, "data from git %s, fixed %.6g ops/s (%s), %d hollow rungs"
            % (prov["git_sha"], run.get("fixed_ops_s", float("nan")),
               os.path.basename(run.get("dir", "?")), len(hollow)))


# ════ drawing ════════════════════════════════════════════════════════════════

def draw_ladder(ax, rows, zorder, hollow=frozenset()):
    """Each path in ORDER: median line + marker + IQR I-bar.  A rung in
    `hollow` gets a hollow marker instead of a solid one. [C18]
    """
    for p in ORDER:
        c = series(rows, p)
        if not c:
            continue
        col, mk, _ = STYLE[p]
        xs = [w for w in LADDER if w in c]
        hol = [(p, w) in hollow for w in xs]
        ax.errorbar(xs, [c[w][0] for w in xs],
                    yerr=[[c[w][0] - c[w][1] for w in xs],
                          [c[w][2] - c[w][0] for w in xs]],
                    color=col, marker=mk, markersize=D_MARKER_SIZE,
                    linewidth=D_DATA_LW, elinewidth=ERR_LW, capsize=ERR_CAP,
                    markeredgewidth=0.0,
                    markevery=[i for i, h in enumerate(hol) if not h],
                    zorder=zorder)
        if any(hol):
            ax.plot([w for w, h in zip(xs, hol) if h],
                    [c[w][0] for w, h in zip(xs, hol) if h], ls="none",
                    marker=mk, markersize=D_MARKER_SIZE, markerfacecolor="white",
                    markeredgecolor=col, markeredgewidth=HOLLOW_MEW,
                    zorder=zorder + 0.5)


def legend_handles():
    """One entry per drawn path, the paths only. [C30]"""
    return [Line2D([], [], color=STYLE[p][0], marker=STYLE[p][1],
                   markersize=D_MARKER_SIZE, linewidth=D_DATA_LW,
                   markeredgewidth=0.0, label=STYLE[p][2])
            for p in ORDER]


def fit_top_margin_to_ticks(fig, ax):
    """Move the box down until the topmost y tick label keeps PAD_IN from the
    canvas top (the top tick sits on the spine, half its label above). [C33]
    """
    for _ in range(2):
        fig.canvas.draw()
        r = fig.canvas.get_renderer()
        y1 = max(t.get_window_extent(r).y1 for t in ax.get_yticklabels()
                 if t.get_text())
        H_px = fig.get_figheight() * fig.dpi
        fig.subplots_adjust(top=fig.subplotpars.top
                            - (y1 - (H_px - PAD_IN * fig.dpi)) / H_px)


def fit_layout(fig, ax):
    """Measured margins, BEFORE the legend (the legend is measured inside the
    final box). [C31] [C32]
    """
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    fit_left_margin(fig, ax, pad_in=PAD_IN)
    fit_right_margin(fig, ax, pad_in=PAD_IN)
    fit_top_margin_to_ticks(fig, ax)
    fit_bottom_margin(fig, ax, pad_in=PAD_IN)
    set_margins_in(fig, **RSF_PAIR_MARGIN_IN)   # the pair prints level [C75]
    center_title_on_canvas(fig, ax, "y", pad_in=PAD_IN)


def add_legend(ax, handles, fig_h):
    if os.environ.get("RSF_LEG"):
        leg = ax.legend(handles=handles, loc=LEG_LOC, ncol=LEG_NCOL,
                        fontsize=LEG_FS, handlelength=LEG_HL,
                        handletextpad=0.22, labelspacing=0.15, borderpad=0.15,
                        columnspacing=0.8, **LEGEND_KW)
        frame_legend_design(leg)
        print("  legend %.1f pt at %s, ncol %d (RSF_LEG override)"
              % (LEG_FS, LEG_LOC, LEG_NCOL))
        return leg
    # [C34]
    leg = ax.legend(handles=handles, loc="upper left", ncol=LEG_IN_NCOL,
                    fontsize=FS_D_LEGEND,
                    handlelength=LEG_HANDLE_PT / FS_D_LEGEND,
                    **LEG_PACK, **LEGEND_KW)
    frame_legend_design(leg)
    print("  legend: inside, upper left, ncol %d, canvas %.2f in"
          % (LEG_IN_NCOL, fig_h))
    return leg


# ════ checks ═════════════════════════════════════════════════════════════════

def check_legend_clear(fig, leg, axes, tol_px=1.0):
    """Count the drawn samples the opaque legend box covers (200 per segment,
    display space), print them with the clearance, and return
    [(series label, n covered)], worst first. [C21]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    bb = leg.get_window_extent(r).expanded(1.0, 1.0)
    hits = {}
    clear_px = None
    for ax in axes:
        for ln in ax.get_lines():
            xs, ys = ln.get_data()
            if len(xs) < 1:
                continue
            pts = ax.transData.transform(list(zip(xs, ys)))
            dense = []
            for i in range(len(pts)):
                dense.append(pts[i])
                if i + 1 < len(pts):
                    x0, y0 = pts[i]
                    x1, y1 = pts[i + 1]
                    dense += [(x0 + (x1 - x0) * t / 200.0,
                               y0 + (y1 - y0) * t / 200.0)
                              for t in range(1, 200)]
            n = 0
            for x, y in dense:
                dx = max(bb.x0 - x, x - bb.x1, 0.0)
                dy = max(bb.y0 - y, y - bb.y1, 0.0)
                d = (dx * dx + dy * dy) ** 0.5
                if clear_px is None or d < clear_px:
                    clear_px = d
                if (bb.x0 - tol_px <= x <= bb.x1 + tol_px
                        and bb.y0 - tol_px <= y <= bb.y1 + tol_px):
                    n += 1
            if n:
                lab = ln.get_label()
                hits[lab] = hits.get(lab, 0) + n
    out = sorted(hits.items(), key=lambda kv: -kv[1])
    print("  legend covers: %s   (clearance %.3f in)" % (
        "; ".join("%s x%d" % (k, v) for k, v in out) if out else "NOTHING",
        (clear_px or 0.0) / fig.dpi))
    return out


def check_y_title_fit(fig, ax, name):
    """Print how far a one-line rotated y title overhangs its box, per end. [C22]"""
    r = fig.canvas.get_renderer()
    box = ax.get_window_extent(r)
    yl = ax.yaxis.label.get_window_extent(r)
    over = (yl.height - box.height) / 2.0 / fig.dpi
    print("  y title %-20s %.3f in tall vs a %.3f in box -> %s %.3f in/end"
          % (name, yl.height / fig.dpi, box.height / fig.dpi,
             "OVERHANGS" if over > 0 else "clears by", abs(over)))
    return over


def main():
    global DATA                 # --data-dir re-points read() and load_source()
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--source", choices=sorted(SOURCES), default=DEFAULT_SOURCE)
    ap.add_argument("--stem", default=STEM)
    ap.add_argument("--out-dir", default=HERE)
    ap.add_argument("--data-dir", default=DATA,
                    help="read the frozen files from here (a candidate "
                         "freeze under log/, before the user picks the run)")
    a = ap.parse_args()
    DATA = a.data_dir
    lat_rows, _bw_rows, hollow, note = load_source(a.source)
    lat_lim, lat_ticks, lat_title = AXES[a.source]["lat"]
    apply_design_rc()

    # 0.75 x a 3-row strip canvas; the key is inside the box. [C27] [C72]
    fig_h = strip_canvas(STRIP_ROWS)[0] * H_SCALE
    fig, ax = new_figure(kind="design", height=fig_h)
    fig.subplots_adjust(top=1.0 - D_TOP_PAD_IN / fig_h, right=0.99)

    # Latency only, solid lines (no bandwidth half since 2026-09-16). [C28] [C29]
    draw_ladder(ax, lat_rows, zorder=4, hollow=hollow)
    ax.set_xlim(*X_LIM)
    ax.set_xticks(X_TICKS)
    ax.set_ylim(*lat_lim)
    ax.set_yticks(lat_ticks)
    ax.set_xlabel(X_TITLE, fontsize=FS_D_X_AXIS)
    ax.set_ylabel(lat_title, fontsize=FS_Y_TITLE)
    frame_axes_design(ax)

    handles = legend_handles()
    fit_layout(fig, ax)
    leg = add_legend(ax, handles, fig_h)

    # ── checks and report ───────────────────────────────────────────────────
    fig.canvas.draw()
    box = ax.get_position()
    print("  box %.3f x %.3f in, left %.3f in, right %.3f in, bottom %.3f in"
          % (box.width * FIG_W, box.height * fig_h, box.x0 * FIG_W,
             (1 - box.x1) * FIG_W, box.y0 * fig_h))
    check_y_title_fit(fig, ax, lat_title)
    covered = check_legend_clear(fig, leg, (ax,))
    lb = leg.get_window_extent(fig.canvas.get_renderer())
    print("  legend %.3f x %.3f in = %.0f%% of the plot box"
          % (lb.width / fig.dpi, lb.height / fig.dpi,
             100 * lb.width * lb.height
             / (box.width * FIG_W * box.height * fig_h * fig.dpi ** 2)))
    check_ink_overflow(fig, prefix="  ")
    assert not covered, (
        "the legend box hides drawn data — see the 'legend covers' line above")
    # A rotated title may overhang its box; ink_overflow is the real guard. [C35]

    os.makedirs(a.out_dir, exist_ok=True)
    for ext in ("pdf", "png"):
        out = os.path.join(a.out_dir, f"{a.stem}.{ext}")
        fig.savefig(out, **({"dpi": 300} if ext == "png" else {}))
        print(f"  wrote {out}")
    print("  " + note)


if __name__ == "__main__":
    main()
