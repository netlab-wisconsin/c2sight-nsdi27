#!/usr/bin/env python3
"""plot_probe_pressure - the eight probe_dir x pressure_dir panels, and the sheet.

Design spec: doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md (the authority)
Results doc: doc/opened_issues/dram_rw_bwlat/README.md

Eight panels = {path2, path4} x probe_dir {read, write} x pressure_dir {read,
write}, one script so they cannot drift apart:
    x = the PRESSURE's achieved bandwidth (its direction is in the x title)
    y = the added latency of the ONE timed probe access
The y scale is shared within a probe_dir row, never across rows.  All eight
PDFs are paper panels on one frame (fig:chara-path2-rw and the Path 4 four):
key inside the box, upper left, no queue witnesses, 3.80 in canvas.  The queue
witnesses survive only on the review sheet's Path 4 cells.

Data:    path2/data, path4/data (frozen; extract_probe_pressure.py owns log/).
Output:  <fig>/<panel>.{pdf,png,_annotated.png}, path24_preview.{pdf,png},
         and copies of the eight PDFs in figs/.
Run:     python3 plot_probe_pressure.py   (as a normal user, not sudo) [C58]
"""
from __future__ import annotations

import json
import math
import os
import sys

import matplotlib
matplotlib.use("Agg")

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))                    # doc/writing/plots
from paperstyle import (apply_design_rc, center_title_on_canvas,  # noqa: E402
                        D_TOP_PAD_IN, FIG_H_PAIR, fit_right_margin,
                        fit_bottom_margin, fit_left_margin)
from rw_panel import (read_points, draw_panel, save_three,  # noqa: E402
                      draw_preview, y_keys, SPREAD_DEFAULT, panel_clearance,
                      add_legend, report_legend, LEGEND_MIN_PT)

FIGURES = ("path2", "path4")
DIRS = ("read", "write")

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── series ──────────────────────────────────────────────────────────────────
# Path 2's own two hues: a local override of the registered path hues. [C59]
PATH2_HUE = {"IntraC": "#7a5195", "InterD": "#c07a3a"}
DIFF_DASH = (5, 2)

# The four line specs per figure, in DRAW ORDER: the two flat `diff` arms go
# down first so the two climbing `same` arms sit on top where they cross.
SERIES = {
    "path2": [
        dict(probe_path="IntraC", imc_rel="diff", colour=PATH2_HUE["IntraC"],
             marker="o", dashes=DIFF_DASH, label="IntraC-diff"),
        dict(probe_path="InterD", imc_rel="diff", colour=PATH2_HUE["InterD"],
             marker="^", dashes=DIFF_DASH, label="InterD-diff"),
        dict(probe_path="IntraC", imc_rel="same", colour=PATH2_HUE["IntraC"],
             marker="o", dashes=None, label="IntraC-same"),
        dict(probe_path="InterD", imc_rel="same", colour=PATH2_HUE["InterD"],
             marker="^", dashes=None, label="InterD-same"),
    ],
    "path4": [
        dict(probe_path="InterC", imc_rel="diff", colour="#924239", marker="s",
             dashes=DIFF_DASH, label="InterC-diff"),
        dict(probe_path="InterCD", imc_rel="diff", colour="#bd8a20", marker="D",
             dashes=DIFF_DASH, label="InterCD-diff"),
        dict(probe_path="InterC", imc_rel="same", colour="#924239", marker="s",
             dashes=None, label="InterC-same"),
        dict(probe_path="InterCD", imc_rel="same", colour="#bd8a20", marker="D",
             dashes=None, label="InterCD-same"),
    ],
}

# ── axis titles ─────────────────────────────────────────────────────────────
# x names the pressure direction ("Achieved", "BW" to fit). [C64]
XLABEL = {
    "read":  "Achieved Read Pressure BW (GB/s)",
    "write": "Achieved Write Pressure BW (GB/s)",
}
YLABEL = "Added Latency (ns)"          # the same on all eight panels and the sheet [C65]

# ── queue witnesses (Path 4 only): the added residency of the probe's queue [C60]
WITNESS_COL = {"read": "rpq_res_delta_ns", "write": "wpq_res_delta_ns"}
WITNESS_KEY = {"read": "RPQ", "write": "WPQ"}            # the key names the queue [C61]
WITNESS_AXIS_TITLE = "Added Residency (ns)"             # the axis names the quantity [C62]
WITNESS_EXTRA = {                                       # path 4 read probe only
    ("path4", "read"): dict(col="rrq_res_delta_ns", key_label="home RRQ"),
}

# ── measured axis ranges (Path 4 and the review sheet) ─────────────────────
#: White above the tallest ink, a multiplier: it pays for the key. [C67]
HEADROOM_FRAC = 1.34

# ── the paper panels: Path 2 [C71], and Path 4 on the same frame [C83]
PATH2_FIG_H_IN = FIG_H_PAIR             # the short canvas of [C81] is retired [C83]
PATH2_Y_TOP = 700                       # fixed; the 600 tick + room for a p75 bar
PATH2_YTICKS = [0, 300, 600]
PATH2_XLIM = (0, 31)                    # one x axis for all four panels [C74]
PATH2_XTICKS = [0, 10, 20, 30]
PATH2_KEY_NCOL = 1                      # one key column on all four [C72]
PATH2_KEY_PACK = dict(borderaxespad=0.15, borderpad=0.12, labelspacing=0.0,
                      handlelength=0.8, handletextpad=0.2,
                      columnspacing=0.6)
PATH2_PAD_RIGHT_IN = 0.06               # canvas edge pads for the margin fits
PATH2_PAD_LEFT_IN = 0.015
PATH2_TITLE_GAP_IN = 0.02               # y title right edge -> x title left edge

# ── the review sheet (rows: figure x probe_dir; columns: pressure_dir) ─────
SHEET_ROWS = [(f, pd) for f in FIGURES for pd in DIRS]
# The sheet and the eight PDFs draw the same panel, bars included
# (test_plot_probe_pressure.py checks this line). [C66]
SHEET_SPREAD = SPREAD_DEFAULT
COPY_DIR = os.path.join(HERE, "figs")   # the eight PDFs, copied for hand-off [C79]

FOOTER = (
    "Colour is the probe path, line style is the iMC arm: solid = pressure on "
    "the probe's own controller (same), dashed = on the alternate one (diff). "
    "Pressure is host cores on the home's own socket in every arm. TWO DIRECTIONS: the x "
    "axis is the PRESSURE's verified net CAS on the target controller, and y "
    "is what the ONE TIMED access cost -- a cold read on the read-probe "
    "panels, a CLFLUSH+MFENCE dirty writeback (host) or a WOWrInvF plus its "
    "Write-Barrier (device) on the write-probe panels. y = loaded p50 minus "
    "matched-solo p50; the marker is the median over the reps and the bar is "
    "that rung's loaded p25/p75 on the same axis. THE Y TITLE READS THE SAME "
    "ON ALL EIGHT AND THE ROWS ARE STILL NOT COMPARABLE: one estimator, but "
    "the microoperation under it changes with the row, so compare where the "
    "knee falls, never absolute height. ON THE REVIEW SHEET'S PATH 4 CELLS ONLY "
    "(no PDF carries them, 2026-09-18), THE THIN DASHED LINES ARE QUEUE "
    "WITNESSES, one per curve, in that curve's colour: dashed = same, dotted "
    "= diff. Every witness on every panel is the same statistic -- the ADDED "
    "RESIDENCY in ns, loaded minus solo, of the queue the probe's own requests "
    "use: the RPQ on a read-probe panel, the WPQ on a write-probe panel, plus "
    "the home CHAs' TOR RRQ on path4's read-probe panels. The key names only "
    "the queue, because the quantity is the same on all of them and belongs to "
    "the axis. IT IS AN AVERAGE "
    "OVER EVERY REQUEST IN THAT QUEUE, so under same-direction pressure it is "
    "the pressure's mean wait and under opposite-direction pressure it is "
    "close to the probe's own; it may not be subtracted from the added latency "
    "as if it were the probe's share. EVERY SUCH CELL CARRIES A RIGHT AXIS and "
    "every witness is read against it: on two of the four it repeats the left "
    "axis tick for tick, which is what one unit and one zero mean, and the two "
    "write-probe read-pressure panels compress theirs because 1508 ns cannot "
    "share a 675 ns frame. A right axis never draws its own gridlines."
)


# ════ data and ranges ════════════════════════════════════════════════════════

def panel_id(figure, probe_dir, pressure_dir):
    return "%s_probe_%s_pressure_%s" % (figure, probe_dir, pressure_dir)


def points_path(figure, probe_dir, pressure_dir):
    return os.path.join(HERE, figure, "data",
                        "probe_%s_pressure_%s_points.csv" % (probe_dir,
                                                             pressure_dir))


def load_all():
    """[(figure, probe_dir, pressure_dir, rows)] for the eight panels, checked:
    eight panels, the four expected line ids each, no WrCur. [C75]
    """
    all_rows = []
    for f in FIGURES:
        for pd_ in DIRS:
            for sd in DIRS:
                p = points_path(f, pd_, sd)
                if not os.path.exists(p):
                    sys.exit("plot_probe_pressure: missing %s -- run "
                             "extract_probe_pressure.py first" % p)
                all_rows.append((f, pd_, sd, read_points(p)))

    if len(all_rows) != 8:
        sys.exit("plot_probe_pressure: %d panels, not 8" % len(all_rows))
    for f, pd_, sd, rows in all_rows:
        want = {s["label"] for s in SERIES[f]}
        got = {r["line_id"] for r in rows}
        if got != want:
            sys.exit("plot_probe_pressure: %s carries %s, wants %s"
                     % (panel_id(f, pd_, sd), sorted(got), sorted(want)))
        # WrCur must never appear: this IP cannot emit it (fpga_spec 4.7).
        for r in rows:
            if "WrCur" in (r.get("probe_opcode") or ""):
                sys.exit("plot_probe_pressure: %s names WrCur"
                         % panel_id(f, pd_, sd))
    return all_rows


def witness_for(figure, probe_dir, pressure_dir):
    """The witness specs of one review-sheet cell (all share one right axis);
    None on the Path 2 cells (author, 2026-09-13). [C63]  No PDF carries a
    witness any more. [C83]
    """
    if figure == "path2":
        return None
    out = [dict(col=WITNESS_COL[probe_dir], label=WITNESS_AXIS_TITLE,
                key_label=WITNESS_KEY[probe_dir])]
    extra = WITNESS_EXTRA.get((figure, probe_dir))
    if extra:
        out.append(dict(extra, label=WITNESS_AXIS_TITLE))
    return out


def nice_ceiling(v, step):
    """Round v up to the next multiple of step, never below step."""
    if not (v == v) or v <= 0:
        return step
    return step * math.ceil(v / step)


def nice_floor(v, step):
    if not (v == v) or v >= 0:
        return 0.0
    return -step * math.ceil(abs(v) / step)


def axis_ranges(all_rows, *, spread=False):
    """MEASURE (xlim, xticks, ylim, yticks) from the data: x per pressure_dir,
    y per probe_dir, both linear from a real 0.  @spread measures y over the
    p25/p75 bounds too. [C68]
    """
    xlim, xticks, ylim, yticks = {}, {}, {}, {}
    ykeys = y_keys(spread)

    for sd in DIRS:
        xs = [r["bw_med_gbps"] for f, pd_, sd_, rows in all_rows if sd_ == sd
              for r in rows if r["bw_med_gbps"] == r["bw_med_gbps"]]
        top = nice_ceiling(max(xs) if xs else 1.0, 5.0)
        step = 10.0 if top > 20 else 5.0
        xlim[sd] = (0, top + step * 0.1)
        xticks[sd] = [t for t in
                      (0, step, 2 * step, 3 * step, 4 * step, 5 * step)
                      if t <= top]

    for pd_ in DIRS:
        ys = [v for f, p, s, rows in all_rows if p == pd_
              for r in rows
              for v in (r[k] for k in ykeys) if v == v]
        # Witnesses are not measured: they live on their own right axis. [C69]
        hi = nice_ceiling(max(ys) if ys else 1.0, 25.0)
        lo = nice_floor(min(ys) if ys else 0.0, 25.0)
        hi = nice_ceiling(hi * HEADROOM_FRAC, 25.0)       # room for the key [C70]
        ylim[pd_] = (lo - 10 if lo < 0 else -10, hi)
        step = 100.0 if hi > 250 else (50.0 if hi > 120 else 25.0)
        yticks[pd_] = [t for t in
                       (0, step, 2 * step, 3 * step, 4 * step, 5 * step,
                        6 * step) if t <= hi]
    return xlim, xticks, ylim, yticks


# ════ the Path 2 paper panels ════════════════════════════════════════════════

def place_x_title_right_of_y_title(fig, ax):
    """The one-line y title is taller than the box and reaches the x-title row,
    so the x title starts just right of the y title's column. [C73]
    """
    fig.canvas.draw()
    r = fig.canvas.get_renderer()
    dpi = fig.dpi
    ybb = ax.yaxis.label.get_window_extent(r)
    xbb = ax.xaxis.label.get_window_extent(r)
    box = ax.get_window_extent(r)
    left = ybb.x1 + PATH2_TITLE_GAP_IN * dpi
    if left + xbb.width > fig.get_figwidth() * dpi - PATH2_PAD_LEFT_IN * dpi:
        print("  x title %.2f in, y title right edge %.2f in, canvas %.2f in" % (xbb.width / dpi, ybb.x1 / dpi, fig.get_figwidth()))
        sys.exit("plot_probe_pressure: x title does not fit right of the y title")
    lx, ly = ax.xaxis.label.get_position()
    ax.xaxis.label.set_position(((left + xbb.width / 2.0 - box.x0) / box.width, ly))


def finish_path2_panel(fig, ax, series, ncol=PATH2_KEY_NCOL,
                       loc="upper left"):
    """Stretch the box to the canvas and put the key in the upper left
    (or @loc: a borrower of this frame may need another corner [C85]).
    Returns the key's daylight to the nearest panel ink, in points."""
    h = fig.get_figheight()
    ax.set_ylabel(YLABEL)
    if ax.get_legend() is not None:
        ax.get_legend().remove()          # draw_panel's measured key
    fig.subplots_adjust(top=1 - D_TOP_PAD_IN / h, right=0.99)
    for _ in range(2):
        fit_right_margin(fig, ax, pad_in=PATH2_PAD_RIGHT_IN)
        center_title_on_canvas(fig, ax, "x", pad_in=PATH2_PAD_RIGHT_IN)
        fit_bottom_margin(fig, ax)
        fit_left_margin(fig, ax, pad_in=PATH2_PAD_LEFT_IN)
        center_title_on_canvas(fig, ax, "y", pad_in=PATH2_PAD_LEFT_IN)
    place_x_title_right_of_y_title(fig, ax)
    leg = add_legend(ax, series, loc=loc, ncol=ncol,
                     pack=PATH2_KEY_PACK)
    fig.canvas.draw()
    bb = leg.get_frame().get_window_extent(fig.canvas.get_renderer())
    return panel_clearance(fig, ax)([bb]) * 72.0


def draw_paper_panel(rows, *, figure, pressure_dir, y_lo):
    """One paper panel, Path 2 or Path 4: the Path 2 frame, that figure's
    series. [C83]"""
    fig, ax = draw_panel(
        rows, series=SERIES[figure], xlabel=XLABEL[pressure_dir],
        ylabel=YLABEL, xlim=PATH2_XLIM, ylim=(y_lo, PATH2_Y_TOP),
        xticks=PATH2_XTICKS, yticks=PATH2_YTICKS,
        witness=None, height=PATH2_FIG_H_IN)
    gap = finish_path2_panel(fig, ax, SERIES[figure])
    return fig, ax, gap


# ════ main ═══════════════════════════════════════════════════════════════════

def sheet_cells(all_rows, xlim, xticks, ylim, yticks):
    """The review sheet's cells; only the left column carries the y title. [C77]"""
    cells = []
    for f, pd_ in SHEET_ROWS:
        for i, sd in enumerate(DIRS):
            rows = next(r for (a, b, c, r) in all_rows
                        if (a, b, c) == (f, pd_, sd))
            cells.append((
                "%s / %s probe / %s pressure" % (f, pd_, sd),
                rows,
                dict(series=SERIES[f], xlabel=XLABEL[sd],
                     ylabel=YLABEL if i == 0 else "",
                     xlim=xlim[sd], ylim=ylim[pd_],
                     xticks=xticks[sd], yticks=yticks[pd_],
                     spread=SHEET_SPREAD,
                     witness=witness_for(f, pd_, sd)),
            ))
    return cells


def main():
    apply_design_rc()
    all_rows = load_all()

    # One y range, over the bars as well as the medians, for the PDFs and the sheet.
    xlim, xticks, ylim, yticks = axis_ranges(all_rows, spread=SPREAD_DEFAULT)
    print("measured axis ranges%s:"
          % (" (holding the p25/p75 bars)" if SPREAD_DEFAULT else ""))
    for sd in DIRS:
        print("  x %-5s pressure: %s ticks %s" % (sd, xlim[sd], xticks[sd]))
    for pd_ in DIRS:
        print("  y %-5s probe   : %s ticks %s" % (pd_, ylim[pd_], yticks[pd_]))

    # ---- the eight individual PDFs -------------------------------------
    for f, pd_, sd, rows in all_rows:
        pid = panel_id(f, pd_, sd)
        print("\n== %s ==" % pid)
        # Path 2 and Path 4 on the one paper frame. [C83]
        fig, ax, gap = draw_paper_panel(rows, figure=f, pressure_dir=sd,
                                        y_lo=ylim[pd_][0])
        print("  key upper left, %.1f pt daylight to any ink, "
              "y top %d, canvas %.2f in"
              % (gap, PATH2_Y_TOP, fig.get_figheight()))
        report_legend(fig, ax, ax.get_legend(), min_pt=LEGEND_MIN_PT)
        save_three(fig, ax, os.path.join(HERE, f), pid,
                   title=pid, footer=FOOTER)

    # ---- the 4x2 review sheet (review only; the paper cites the PDFs) [C76]
    cells = sheet_cells(all_rows, xlim, xticks, ylim, yticks)
    prov_path = os.path.join(HERE, "probe_pressure_provenance.json")
    run_id = ""
    if os.path.exists(prov_path):
        run_id = json.load(open(prov_path)).get("source", {}).get("run_id", "")
    # The canonical review-sheet name, eight panels. [C78]
    draw_preview(cells,
                 os.path.join(HERE, "path24_preview.pdf"),
                 os.path.join(HERE, "path24_preview.png"),
                 suptitle=("dram_rw_bwlat rev 2 -- rows: probe direction, "
                           "columns: pressure direction   (run %s)" % run_id),
                 ncols=2)
    print("\nreview sheet (8 panels) -> path24_preview.{pdf,png}")

    copy_pdfs(all_rows)


def copy_pdfs(all_rows):
    """Copy the eight panel PDFs into COPY_DIR on every render, and remove any
    stale `path*_probe_*` PDF there; other files are only reported. [C80]
    """
    import glob
    import shutil

    os.makedirs(COPY_DIR, exist_ok=True)
    want = set()
    for f, pd_, sd, _ in all_rows:
        pid = panel_id(f, pd_, sd)
        src = os.path.join(HERE, f, pid + ".pdf")
        if not os.path.exists(src):
            sys.exit("plot_probe_pressure: %s was not rendered" % src)
        shutil.copyfile(src, os.path.join(COPY_DIR, pid + ".pdf"))
        want.add(pid + ".pdf")

    stale, foreign = [], []
    for p in sorted(glob.glob(os.path.join(COPY_DIR, "*"))):
        name = os.path.basename(p)
        if name in want:
            continue
        if name.startswith(("path2_probe_", "path4_probe_")):
            os.remove(p)
            stale.append(name)
        else:
            foreign.append(name)

    print("copied %d panel PDFs -> %s/" % (len(want),
                                           os.path.relpath(COPY_DIR, HERE)))
    if stale:
        print("  removed %d stale panel(s): %s" % (len(stale),
                                                   ", ".join(stale)))
    if foreign:
        print("  WARN the tray also holds %s -- it is a PDF-only hand-off "
              "tray; remove them by hand" % ", ".join(foreign))


if __name__ == "__main__":
    main()
