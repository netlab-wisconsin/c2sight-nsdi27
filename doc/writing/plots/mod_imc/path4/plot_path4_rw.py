#!/usr/bin/env python3
"""plot_path4_rw - paper figures path4_read and path4_write.

File:        doc/writing/plots/mod_imc/path4/plot_path4_rw.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Two half-column panels for the Path4 set -- the two probe paths whose DRAM
    home is socket 0, the far memory.  Reads ONLY the frozen CSVs in data/;
    extract_path24_rw.py is the one script that touches log/.

      path4_read  : x = verified DRAM READ  bandwidth on S0's controllers
      path4_write : x = verified DRAM WRITE bandwidth on S0's controllers
      both        : y = added COLD-READ latency.  The probe is a read in both
                    panels, so the write panel answers "what does write media
                    load do to a read probe", not "how long a write takes".

    FOUR LINES PER PANEL (ds s3.1): the two probe paths that share this home
    socket, each in its two iMC arms.

      InterC-same    InterC-diff      S1 host core -> S0 DRAM
      InterC/D-same  InterC/D-diff    CXL device   -> S0 DRAM

    `same` / `diff` is the iMC relation: whether the host pressure targets the
    probe's OWN memory controller or the alternate one.  The pressure is
    always home-local host cores -- on this figure that means S0 cores, the
    home socket, not the socket the probe issues from.

    COLOUR IS NOT A LOCAL CHOICE.  `InterC` is the registered red #924239 with
    marker `s`, `InterC/D` the registered brown #bd8a20 with marker `D`
    (PLOT_STYLE.md sC2).  Colour is the PATH and line style is the ARM
    (solid `same`, dotted `diff`), the dram_bwlat combined-figure rule from
    PLOT_STYLE.md sC4.  The brown's markers are load-bearing: it sits at protan
    dE 8.0 against path2's green and at exactly 3.0:1 contrast, both of which
    are legal only with a secondary encoding (PLOT_STYLE.md sC2.1).

Usage:
    python3 doc/writing/plots/mod_imc/path4/plot_path4_rw.py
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

# Draw order, the dash convention and the four-entry legend are path2's;
# see ../path2/plot_path2_rw.py for the reasoning.  All four specs carry a
# label: the box names the LINES, not just the paths.
# The CSV spells the device path `InterCD` (no slash -- it is an identifier);
# the LABEL is `InterC/D`, which is how PLOT_STYLE.md sC2 spells the path and
# therefore how the caption must spell it too.
SERIES = [
    dict(probe_path="InterC", imc_rel="diff", colour="#924239", marker="s",
         dashes=(5, 2), label="InterC-diff"),
    dict(probe_path="InterCD", imc_rel="diff", colour="#bd8a20", marker="D",
         dashes=(5, 2), label="InterC/D-diff"),
    dict(probe_path="InterC", imc_rel="same", colour="#924239", marker="s",
         dashes=None, label="InterC-same"),
    dict(probe_path="InterCD", imc_rel="same", colour="#bd8a20", marker="D",
         dashes=None, label="InterC/D-same"),
]

# Axis ranges are MEASURED from data/*.csv (2026-09-01 formal run):
#   read   x tops at 30.2 GB/s, y spans -2.5 .. +226.1 (bar top +282.2)
#   write  x tops at 25.4 GB/s, y spans -2.5 .. +335.2 (bar top +343.3)
#
# The y range and its reasoning are SHARED WITH path2 ON PURPOSE -- one span
# for all four panels of the set, so the four can be read against each other.
# See ../path2/plot_path2_rw.py for why it is linear and why it crosses 0.
# If one of the four moves, all four move: keep these two blocks equal.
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

# THE Y TITLE IS THE SET'S, NOT THIS FIGURE'S.  Same string as
# ../path2/plot_path2_rw.py, where the wording and the reason for it are
# written down; the "keep these two blocks equal" rule above covers it too.
YLABEL = "Added Latency (ns)"

FIGURE = "path4"
RUN_ID = "formal_20260901_041803"

FOOTER = ("Path4 = the two probe paths whose DRAM home is the remote socket (RS): "
          "InterC = local-socket (LS) host core -> RS DRAM, InterC/D = CXL device -> RS DRAM. Colour "
          "is the path, line style is the iMC arm: solid = pressure on the "
          "probe's own controller (same), dotted = on the alternate one "
          "(diff). Pressure is host cores on the home's own socket (RS) in every arm. x = "
          "net CAS_COUNT.RD (read panel) / .WR (write panel) on the target "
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
