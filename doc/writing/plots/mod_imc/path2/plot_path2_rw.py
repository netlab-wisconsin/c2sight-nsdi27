#!/usr/bin/env python3
"""plot_path2_rw - paper figures path2_read and path2_write.

File:        doc/writing/plots/mod_imc/path2/plot_path2_rw.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Two half-column panels for the Path2 set -- the two probe paths whose DRAM
    home is socket 1.  Reads ONLY the frozen CSVs in data/;
    extract_path24_rw.py is the one script that touches log/.

      path2_read  : x = verified DRAM READ  bandwidth on S1's controllers
      path2_write : x = verified DRAM WRITE bandwidth on S1's controllers
      both        : y = added COLD-READ latency.  The probe is a read in both
                    panels, so the write panel answers "what does write media
                    load do to a read probe", not "how long a write takes".

    FOUR LINES PER PANEL (ds s3.1): the two probe paths that share this home
    socket, each in its two iMC arms.

      IntraC-same  IntraC-diff    S1 host core -> S1 DRAM
      InterD-same  InterD-diff    CXL device   -> S1 DRAM

    `same` / `diff` is the iMC relation: whether the host pressure targets the
    probe's OWN memory controller or the alternate one.  The pressure is
    always home-local host cores, in both arms and on both paths.

    COLOUR IS NOT A LOCAL CHOICE.  `IntraC` is the registered blue #236292
    with marker `o`, `InterD` the registered green #468f63 with marker `^`
    (PLOT_STYLE.md sC2).  Colour is the PATH and line style is the ARM
    (solid `same`, dotted `diff`), the dram_bwlat combined-figure rule from
    PLOT_STYLE.md sC4.  The markers are not decoration: the green must stay
    separable from path4's brown under protan (PLOT_STYLE.md sC2.1).

Usage:
    python3 doc/writing/plots/mod_imc/path2/plot_path2_rw.py
    Run as a NORMAL USER, not under sudo: matplotlib is a --user install here.
"""
from __future__ import annotations

import os
import sys

import matplotlib
matplotlib.use("Agg")

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, os.path.dirname(os.path.dirname(HERE)))
from paperstyle import apply_design_rc                   # noqa: E402
from rw_panel import (read_points, draw_panel, save_three,   # noqa: E402
                      draw_preview)

# DRAW ORDER IS PART OF THE DESIGN: the two flat `diff` arms go down first, so
# the two climbing `same` arms sit on top of them where they cross near 0.
#
# ALL FOUR SPECS CARRY A LABEL, and the legend is a four-entry box in the
# design canvas's upper-left corner -- the shape ws_residency.png uses for its
# own four lines.  The handle draws colour + marker + dash together, because
# that is the whole identity: colour and marker are the probe PATH
# (PLOT_STYLE.md sC2, do not re-pick them) and the dash is the iMC ARM
# (solid = `same`, dashed = `diff`; PLOT_STYLE.md sC4).  Naming all four in the
# box is what lets the caption stop carrying the key.
#
# The dash is (5, 2) points, ws_residency's, not a dotted `:`: at 2.0 pt line
# width a dotted line reads as a row of dots rather than a line, and the two
# `diff` arms are the ones that have to read as a flat baseline.
SERIES = [
    dict(probe_path="IntraC", imc_rel="diff", colour="#236292", marker="o",
         dashes=(5, 2), label="IntraC-diff"),
    dict(probe_path="InterD", imc_rel="diff", colour="#468f63", marker="^",
         dashes=(5, 2), label="InterD-diff"),
    dict(probe_path="IntraC", imc_rel="same", colour="#236292", marker="o",
         dashes=None, label="IntraC-same"),
    dict(probe_path="InterD", imc_rel="same", colour="#468f63", marker="^",
         dashes=None, label="InterD-same"),
]

# Axis ranges are MEASURED from data/*.csv (2026-09-01 formal run), not
# inherited from the withdrawn five-line figures:
#   read   x tops at 29.5 GB/s, y spans -5.0 .. +238.2 (bar top +298.1)
#   write  x tops at 25.5 GB/s, y spans -2.5 .. +357.5 (bar top +357.6)
#
# THE LEGEND SITS UPPER LEFT in both panels because that corner is the empty
# one in all four panels of the set: every curve climbs to the right, so the
# key never has to move and the four panels are read the same way.  The
# measured daylight is printed on every run and recorded in log.md s7.
#
# ONE y RANGE FOR ALL FOUR PANELS of the set, -25..380 ns with ticks every
# 100.  The withdrawn version put every panel on its own y and had to warn in
# the caption that the slopes were not comparable; these four now hold the
# same span, so path2 and path4, read and write, can be read against each
# other directly.  The read panels pay ~20 % headroom for that, and the
# headroom is where the two curve labels sit.
#
# The y is LINEAR and crosses a real 0 (no log, no scale break): the span is
# 15x, not the 360x the withdrawn HDM row forced, and the parked rung plus the
# device paths' small negative deltas are points a log axis cannot carry.
# 0 ns is a gridline, which is the reference the whole figure is about.
#
# x KEEPS ITS OWN RANGE PER DIRECTION (ds s6 H7): write media saturates lower
# than read, so a shared x would be a claim the campaign does not make.  Same
# tick pitch (10 GB/s) in both, anchored at a real 0.
PANELS = {
    "read": dict(
        xlabel="Verified Read BW (GB/s)",
        xlim=(0, 32), xticks=[0, 10, 20, 30],
    ),
    "write": dict(
        xlabel="Verified Write BW (GB/s)",
        xlim=(0, 27), xticks=[0, 10, 20],
    ),
}

YLIM = (-25, 380)
YTICKS = [0, 100, 200, 300]

# "Added Latency (ns)" (2026-09-01, user: "y 轴改成 added latency (ns)").  This
# DROPS the word `Read` from "Added Read\nLatency (ns)", which every panel of
# this set carried until now, so that these four panels and the four in
# ldir_sf_busy/sfb_4_figs/ name their y quantity with the SAME words -- the two
# sets sit in the same section and the reader compares their slopes.
#
# What the dropped word said is not lost, only moved: the probe is a COLD READ
# in the write panel too, and that sentence is in FOOTER, in caption.md §1 and
# in writing.tex.  Both are load-bearing now; neither may drop it.
#
# ONE LINE, not two.  MEASURED on the 2026-09-01 render (path2 read, design
# canvas), rotated ink against the plot box it is centred on:
#
#   "Added Latency (ns)"        0.300 x 2.865 in   box 5.485 x 2.889 in
#   "Added\nLatency (ns)"       0.628 x 1.823 in   box 5.157 x 2.889 in
#
# The one-line title spans 99 % of the box HEIGHT -- 0.024 in of slack -- and
# ink_overflow() reports clean on all four panels, because the box height is
# H - B - T and neither term depends on this string.  It is the width that
# pays: the two-line break is 0.33 in wider, and that 0.33 in comes straight
# out of the plot box, on every panel of the set.  So the break buys nothing
# here and costs 6 % of the drawing area; it stays off until some future edit
# shortens the box, at which point the second line goes after "Added".
YLABEL = "Added Latency (ns)"

FIGURE = "path2"
RUN_ID = "formal_20260901_041803"

FOOTER = ("Path2 = the two probe paths whose DRAM home is the local socket (LS): "
          "IntraC = LS host core -> LS DRAM, InterD = CXL device -> LS DRAM. Colour is "
          "the path, line style is the iMC arm: solid = pressure on the "
          "probe's own controller (same), dotted = on the alternate one "
          "(diff). Pressure is host cores on the home's own socket in every arm. x = net "
          "CAS_COUNT.RD (read panel) / .WR (write panel) on the target "
          "controller. y = loaded p50 minus matched-solo p50 of a COLD READ "
          "in both panels; the marker is the median over the reps "
          "and no spread bar is drawn. Run "
          "log/dram_rw_bwlat/formal_20260901_041803.")


def panel_kwargs(direction):
    """The draw_into() kwargs for one direction.

    Exported for a combined sheet. Its consumer, make_path24_preview.py, was
    deleted 2026-09-01 when path24_preview.{pdf,png} became rev 2's eight-panel
    sheet; this stays because it is the honest split between what a panel
    decides and what a sheet arranges, and the next sheet will want it. It puts
    combined sheet WITHOUT a second copy of the hue, marker and axis ranges --
    those are this figure's own decisions and this file is where they live.
    """
    cfg = PANELS[direction]
    return dict(series=SERIES, xlabel=cfg["xlabel"],
                ylabel=YLABEL,
                xlim=cfg["xlim"], ylim=YLIM,
                xticks=cfg["xticks"], yticks=YTICKS)


def panel_cells():
    """(title, rows, kwargs) per direction, READ FIRST -- read left, write right."""
    out = []
    for direction in ("read", "write"):
        rows = read_points(os.path.join(HERE, "data",
                                        "%s_points.csv" % direction))
        n_no = sum(1 for r in rows if not r["admitted"])
        title = "%s %s%s" % (FIGURE, direction,
                             "  (%d rung hollow)" % n_no if n_no else "")
        out.append((title, rows, panel_kwargs(direction)))
    return out


def main():
    apply_design_rc()                      # FIRST, before any Figure exists
    for direction in ("read", "write"):
        rows = read_points(os.path.join(HERE, "data",
                                        "%s_points.csv" % direction))
        fig, ax = draw_panel(rows, **panel_kwargs(direction))
        n_no = sum(1 for r in rows if not r["admitted"])
        save_three(fig, ax, HERE, "%s_%s" % (FIGURE, direction),
                   title="%s %s: cold-read latency vs verified DRAM %s BW"
                         % (FIGURE.capitalize(), direction, direction),
                   footer=FOOTER + (" %d rung(s) hollow." % n_no if n_no
                                    else " All rungs admitted."))

    # The figure-local review sheet: read left, write right, one canvas.
    draw_preview(panel_cells(),
                 os.path.join(HERE, "%s_preview.pdf" % FIGURE),
                 os.path.join(HERE, "%s_preview.png" % FIGURE),
                 suptitle="%s review sheet -- %s" % (FIGURE, RUN_ID), ncols=2)


if __name__ == "__main__":
    main()
