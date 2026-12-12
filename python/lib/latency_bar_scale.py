#!/usr/bin/env python3
"""One fixed y-axis scale shared by every latency bar chart in this repo.

Problem it solves
-----------------
Each plotter used to auto-scale its own y-axis (`ax.set_ylim(0, 1.1 * max)`), so
the same latency drew a different bar height in each figure: 400 ns was a tall
bar in `bar_I_R.png` (max ~600 ns) and a short one in `bar_M_R.png` (max
~1040 ns). Charts could not be compared by eye or laid side by side.

How it is fixed
---------------
A bar's height on the page is decided by two numbers. This module pins BOTH:

  * `Y_MAX_NS`  — the y-axis always spans 0 .. Y_MAX_NS ns, in every figure;
  * `AXES_H_IN` — the axes box (the plotting rectangle) is always this many
    inches tall, in every figure.

So the scale is the constant `AXES_H_IN / Y_MAX_NS` inches per ns everywhere,
and 400 ns is literally the same number of pixels tall in every PNG.

Pinning `Y_MAX_NS` alone is not enough. `fig.tight_layout()` shrinks the axes
box to make room for the title, the rotated x tick labels and the legend — and
those differ per chart, so the axes box height (inches) would still differ. That
is why the padding here is given in INCHES, not in the usual figure fractions,
and applied with `subplots_adjust`. Callers must NOT call `tight_layout()`
afterwards; it would undo the fixed geometry.

`savefig(..., bbox_inches="tight")` is still safe: it only crops or grows the
saved canvas around the axes. It never rescales the axes box.

Usage
-----
    import latency_bar_scale as ybar

    fig, ax = plt.subplots(figsize=(16, ybar.fig_height_in()))
    ...draw bars...
    ybar.apply(fig, ax, y_max=args.ymax)        # ylim + fixed axes geometry
    fig.savefig(path, dpi=ybar.DPI, bbox_inches="tight")

Pass `y_max=None` to opt out and auto-scale that one figure the old way (the
`--ymax auto` CLI escape hatch in the plotters).
"""
from __future__ import annotations

import sys

from matplotlib.ticker import MultipleLocator

# ── the fixed scale ──────────────────────────────────────────────────────────
# Full-scale of the y-axis, in ns. Must cover the tallest thing drawn in any
# chart: the tallest whisker, AND the highest reference hline. Measured on the
# reference run (results/cacheline_state_lat_20260615_new_s_construction):
#   * largest corner p75 over all 330 corners = 1042 ns (M_R, HDM home);
#   * highest reference line now  491 ns (w_hdm) — the calibration rows that used
#     to reach 1301 ns are no longer drawn (see REF_LABEL in
#     plot_cacheline_state_bar.py).
# So 1100 clears the data by ~6%, which is enough for the value label above the
# tallest whisker. The plotters warn on stderr when anything would be clipped.
Y_MAX_NS = 1100.0

# Height of the axes box, in inches. Together with Y_MAX_NS this is the scale:
# 5.6 in / 1100 ns = 5.09e-3 in/ns = 0.71 px per ns at DPI 140.
AXES_H_IN = 5.6

# Padding around the axes box, in INCHES (see module docstring on why not
# fractions). Sized for the busiest chart so nothing is clipped anywhere.
PAD_TOP_IN = 0.95      # title
PAD_BOTTOM_IN = 2.30   # rotated x tick labels + the `home=` group annotations
PAD_LEFT_IN = 1.05     # y tick labels + y label
PAD_RIGHT_IN = 1.75    # reference-line labels drawn outside the right spine

# Multi-panel figures (bar_all_corners) carry a figure-level legend and a
# suptitle above the axes, so they need a taller top pad — same axes height.
PAD_TOP_COMBINED_IN = 2.10

# One DPI for every chart. The inches-per-ns scale only becomes an equal PIXEL
# height if the DPI matches too.
DPI = 140


def fig_height_in(pad_top: float = PAD_TOP_IN,
                  pad_bottom: float = PAD_BOTTOM_IN) -> float:
    """Figure height (inches) that gives an AXES_H_IN-tall axes box.

    Use this for the `figsize=` height of every latency bar figure."""
    return AXES_H_IN + pad_top + pad_bottom


def nice_step(y_max: float) -> float:
    """A round y tick step giving roughly 8-14 gridlines over 0..y_max."""
    for step in (10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000):
        if y_max / step <= 14:
            return float(step)
    return y_max / 10.0


def apply(fig, axes, y_max: float | None = Y_MAX_NS,
          pad_top: float = PAD_TOP_IN,
          pad_bottom: float = PAD_BOTTOM_IN,
          pad_left: float = PAD_LEFT_IN,
          pad_right: float = PAD_RIGHT_IN,
          wspace: float = 0.06,
          data_max: float | None = None,
          what: str = "") -> None:
    """Pin the y-axis and the axes-box geometry of one latency bar figure.

    `axes` is a single Axes or a list of them (a shared-y panel row). When
    `y_max` is None the y-axis is left as the caller set it (auto-scale mode) and
    only the geometry is pinned. `data_max` (the tallest whisker actually drawn)
    is only used to warn about clipping; `what` names the chart in that warning.
    """
    ax_list = list(axes) if isinstance(axes, (list, tuple)) else [axes]

    if y_max is not None:
        if data_max is not None and data_max > y_max:
            print(f"  WARNING: {what or 'chart'} reaches {data_max:.0f} ns but the "
                  f"fixed scale tops out at {y_max:.0f} ns — bars are CLIPPED. "
                  f"Re-run with --ymax {int(y_max + 200)} (or edit Y_MAX_NS in "
                  f"python/lib/latency_bar_scale.py).", file=sys.stderr)
        step = nice_step(y_max)
        for ax in ax_list:
            ax.set_ylim(0, y_max)
            ax.yaxis.set_major_locator(MultipleLocator(step))

    w_in, h_in = fig.get_size_inches()
    fig.subplots_adjust(left=pad_left / w_in,
                        right=1.0 - pad_right / w_in,
                        bottom=pad_bottom / h_in,
                        top=1.0 - pad_top / h_in,
                        wspace=wspace)


def add_ymax_arg(ap, help_extra: str = "") -> None:
    """Add the shared `--ymax` option to an argparse parser."""
    ap.add_argument("--ymax", default=str(Y_MAX_NS), metavar="NS",
                    help=f"y-axis full scale in ns (default {Y_MAX_NS:.0f}, the "
                         "fixed repo-wide scale — the same latency is then the "
                         "same bar height in every chart). Pass 'auto' to "
                         "auto-scale each figure to its own data instead. "
                         + help_extra)


def parse_ymax(ap, value: str) -> float | None:
    """Turn the `--ymax` string into a float, or None for 'auto'."""
    if str(value).strip().lower() == "auto":
        return None
    try:
        y = float(value)
    except ValueError:
        ap.error(f"--ymax: expected a number of ns or 'auto', got {value!r}")
    if y <= 0:
        ap.error("--ymax must be > 0")
    return y
