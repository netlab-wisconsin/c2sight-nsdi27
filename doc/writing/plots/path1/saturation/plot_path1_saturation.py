#!/usr/bin/env python3
"""plot_path1_saturation.py -- Path 1 and Path 3 saturation, the DEVICE-RULES cut.

One figure per path, one box, one linear y axis in GB/s:
    host read  and host write   curves over 1..16 issuer threads
    device RdCurr / RdShared    horizontal rules (the device has no thread axis)
    device ItoMWr / WOWrInvF / RdOwn   horizontal rules
Every line has its own colour, texture and legend entry.  The RdCurr rule's
short dash means LOWER BOUND (it sits on the issue engine's cap).

This is NOT the paper cut any more: the paper uses the curve + table render
(plot_path1_saturation_table.py -> ../../plot_saturation_tables.py), which
imports this module for its loaders, palette and PATHS.

Data:    data/host_curves.csv, host_curves_wr.csv, device_marks.csv,
         device_marks_wr.csv (extract_path1_data.py, extract_write_series.py)
Output:  <group>/saturation/<stem>_devrules.{pdf,png} and _annotated.png,
         for path1/ and path3/
Run:     python3 plot_path1_saturation.py [--path 1|3] [--solve] [C2]
"""

import argparse
import csv
import math
import os
import sys
import textwrap

import matplotlib
matplotlib.use("Agg")                      # BEFORE pyplot
import matplotlib.pyplot as plt            # noqa: E402
from matplotlib.lines import Line2D        # noqa: E402
from matplotlib.ticker import FixedLocator, FuncFormatter   # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))            # doc/writing/plots
# (several names below are re-exported: the *_preview.py scripts read them
# from this module)
from paperstyle import (INK, LEGEND_KW, FIG_W_DESIGN, FIG_H_PAIR,   # noqa: E402
                        ink_overflow, FS_D_LEGEND,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_Y_AXIS,
                        D_TOP_PAD_IN, D_DATA_LW, D_MARKER_SIZE,
                        D_MARKER_EDGE_LW,
                        apply_design_rc, frame_axes_design,
                        fit_left_margin,
                        autosize_legend, polyline_clearance)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
PLOTS = os.path.dirname(os.path.dirname(HERE))          # doc/writing/plots

# ════ parameters: edit here ══════════════════════════════════════════════════

# ── type ────────────────────────────────────────────────────────────────────
FS_X_TICK = FS_Y_TICK = FS_D_TICK
FS_X_AXIS = FS_D_X_AXIS
FS_Y_AXIS = FS_D_Y_AXIS
TS_TITLE = 13.0                # annotated render only: title
TS_FOOT = 8.5                  # annotated render only: footnotes
FOOTNOTE_WRAP = 92

# ── canvas ──────────────────────────────────────────────────────────────────
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
BOTTOM_PAD_IN = 0.57

# ── legend: one size (FS_D_LEGEND); autosize_legend searches the shape [C3]
FS_LEG_CEIL = FS_D_LEGEND
LEG_NCOLS = (1, 2, 3, 4, 5, 6, 7)                    # one-block column counts [C4]
LEG_SPLIT_TOPS = [(nc, nc * rows) for nc in (2, 3, 4) for rows in (1, 2)]
LEG_MIN_GAP_IN = 0.055         # daylight from the edge of the nearest ink [C5]
LEG_CLEAR_PT = LEG_MIN_GAP_IN * 72.0      # the same floor, for the report
LEG_HANDLE_PT = 23.2           # fixed handle length: the dash patterns stay legible [C6]
LEG_PACK = dict(handletextpad=0.14, labelspacing=0.06,       # [C7]
                columnspacing=0.18, borderpad=0.08)

# ── colours: one hue per line, shared with the other path figures [C8]
C_HOST_R_NEAR = "#236292"     # blue       - IntraC   (holder on socket 1)
C_HOST_R_FAR = "#924239"      # red        - InterC   (holder on socket 0)
C_HOST_W = "#d87495"          # rose       - the host RFO store, either path
C_DEV_R_NEAR = "#468f63"      # green      - InterD
C_DEV_R_FAR = "#bd8a20"       # brown      - InterC/D
C_DEV_ITOMWR = "#974dbf"      # violet
C_DEV_WOWRINVF = "#36b8c4"    # teal
C_DEV_RDOWNNODATA = "#345bfa"  # blue-violet - the allocating write [C9]

# ── line widths, markers, dashes ────────────────────────────────────────────
HOST_LW = D_DATA_LW
HOST_MS = D_MARKER_SIZE / 1.3  # one step under the family marker (2026-09-16 night)
DEV_LW = D_DATA_LW             # a device rule is DATA, not furniture
DASH_DEV_R = (2.5, 2.5)        # RdCurr: short dash = LOWER BOUND
DASH_DEV_R_SHARED = (7.0, 2.5)  # RdShared: same hue, long dash, not a bound [C10]
DASH_ITOMWR = (0.8, 1.6)                        # dotted
DASH_WOWRINVF = (4.0, 1.6, 0.8, 1.6)            # dash-dot
DASH_RDOWNNODATA = (4.0, 1.6, 0.8, 1.6, 0.8, 1.6)   # dash-dot-dot

# ── output names: this cut carries the suffix; the plain stem is the paper cut [C11]
DEVRULES_SUFFIX = "_devrules"

# ── the two paths: everything that differs between the figures [C12]
#   host / dev   series keys in data/;  stem  the figure's identity
#   y_ticks / y_lim  solved per path (--solve);  note  the annotated render's text
PATHS = {
    "1": dict(host="IntraC", dev="InterD", group="path1",
              stem="path1_bw_saturation", title="path1",
              c_host_r=C_HOST_R_NEAR, c_dev_r=C_DEV_R_NEAR,
              y_ticks=[0, 100, 200, 300], y_lim=(0.0, 300.0),
              leg_loc="upper left",
              note="Both agents read a copy held on LS, the requester's "
                   "own socket -- the near holder. Path 3 is the same forward "
                   "with the copy moved to the remote socket (RS), and it is "
                   "drawn in its own figure."),
    "3": dict(host="InterC", dev="InterC/D", group="path3",
              stem="path3_bw_saturation", title="path3",
              c_host_r=C_HOST_R_FAR, c_dev_r=C_DEV_R_FAR,
              y_ticks=[0, 25, 50, 75, 100, 125], y_lim=(0.0, 125.0),
              leg_loc="upper left",
              note="Both agents read a copy held on the remote socket (RS), one "
                   "UPI hop from the requester -- the far holder. Path 1 is the "
                   "same forward with the copy on the requester's own socket, "
                   "and it is drawn in its own figure."),
}

# ── axes ────────────────────────────────────────────────────────────────────
# Linear x from 0; the "1" tick label is dropped, the 1-thread point is drawn. [C13]
X_TICKS = [0, 2, 4, 6, 8, 10, 12, 14, 16]
X_LIM = (0.0, 17.0)           # 0 AT the y spine; 1 thread of margin right of 16
# y is solved per path: see PATHS and --solve. [C14]

# ── device series, in drawing / legend order ────────────────────────────────
# Reads: (hint key in data/, legend name, dash). [C15]
DEV_RD_HINTS = [("nc", "RdCurr", DASH_DEV_R),
                ("shared", "RdShared", DASH_DEV_R_SHARED)]
DEV_WR_OPCODES = ["ItoMWr", "WOWrInvF", "RdOwnNoData"]
DEV_WR_STYLE = {"ItoMWr": (C_DEV_ITOMWR, DASH_ITOMWR),
                "WOWrInvF": (C_DEV_WOWRINVF, DASH_WOWRINVF),
                "RdOwnNoData": (C_DEV_RDOWNNODATA, DASH_RDOWNNODATA)}
# Legend names of the write rules; the data keys stay the opcode. [C16]
DEV_WR_DISPLAY = {"ItoMWr": "ItoMWr", "WOWrInvF": "WOWrInvF",
                  "RdOwnNoData": "RdOwn"}


# ════ data ═══════════════════════════════════════════════════════════════════

def load_host():
    """{series: [(threads, GB/s), ...]} from data/host_curves.csv.  A row with
    a gate other than PASS is refused."""
    path = os.path.join(DATA, "host_curves.csv")
    if not os.path.exists(path):
        raise SystemExit(
            "no %s yet.\n"
            "  Run the campaign, then check_c2c.py, then extract_path1_data.py.\n"
            "  data/ holds FROZEN measurements only -- there is deliberately no\n"
            "  placeholder here, because a figure drawn from invented numbers\n"
            "  looks exactly like one drawn from real ones." % path)
    rows = list(csv.DictReader(open(path)))
    out = {}
    for r in rows:
        if r["gate"] != "PASS":
            raise SystemExit("REFUSED: %s row %s t%s carries gate=%s.  The "
                             "extractor should not have written it; a failed "
                             "gate means the row measured something other than "
                             "its name." % (path, r["series"], r["threads"],
                                            r["gate"]))
        out.setdefault(r["series"], []).append(
            (int(r["threads"]), float(r["gbs_median"])))
    for v in out.values():
        v.sort()
    return out


def load_device():
    """{(series, hint): (GB/s, kind, duty, hollow, source)}.  Keyed by hint
    too, and a duplicate key is refused. [C17]
    """
    path = os.path.join(DATA, "device_marks.csv")
    if not os.path.exists(path):
        return {}
    out = {}
    for r in csv.DictReader(open(path)):
        k = (r["series"], r["hint"])
        if k in out:
            raise SystemExit("REFUSED: %s has two rows for %s %s"
                             % (path, k[0], k[1]))
        out[k] = (float(r["gbs_best"]), r["kind"], float(r["duty_min"]),
                  bool(int(r["hollow"])), r.get("source", ""))
    return out


def load_host_wr():
    """({series: [(threads, GB/s stored)]}, [SPEC_READ cells]) from
    data/host_curves_wr.csv.  SPEC_READ is allowed; any other non-PASS gate is
    refused. [C18]
    """
    path = os.path.join(DATA, "host_curves_wr.csv")
    if not os.path.exists(path):
        return {}, []
    out, spec = {}, []
    for r in csv.DictReader(open(path)):
        if r["gate"] not in ("PASS", "SPEC_READ"):
            raise SystemExit("REFUSED: %s row %s t%s carries gate=%s"
                             % (path, r["series"], r["threads"], r["gate"]))
        if r["gate"] == "SPEC_READ":
            spec.append((r["series"], int(r["threads"])))
        out.setdefault(r["series"], []).append(
            (int(r["threads"]), float(r["gbs_stored_median"])))
    for v in out.values():
        v.sort()
    return out, spec


def load_device_wr():
    """{opcode: {series: GB/s}} for the SHARD placement at the unpaced rung
    (GB/s over the timed pass). [C19]
    """
    path = os.path.join(DATA, "device_marks_wr.csv")
    if not os.path.exists(path):
        return {}
    out = {}
    for r in csv.DictReader(open(path)):
        if r["placement"] != "shard" or int(r["rate_cap_mops"]) != 0:
            continue
        out.setdefault(r["opcode"], {})[r["series"]] = float(r["gbs_median"])
    return out


# ════ layout helpers ═════════════════════════════════════════════════════════

def row_major(handles, ncol):
    """Reorder handles so a multi-column legend READS left to right
    (matplotlib fills column by column). [C20]
    """
    nrow = -(-len(handles) // ncol)
    out = []
    for c in range(ncol):
        for r in range(nrow):
            i = r * ncol + c
            if i < len(handles):
                out.append(handles[i])
    return out


def report_legend_clear(fig, ax, arts, drawn):
    """Print where the sized legend sits and which line it came closest to,
    using the same measurement autosize_legend() sized against. [C21]
    """
    rend = fig.canvas.get_renderer()
    boxes = [a.get_window_extent(rend) for a in arts]
    inv = ax.transData.inverted()
    for i, b in enumerate(boxes):
        (x0, y0), (x1, y1) = (inv.transform((b.x0, b.y0)),
                              inv.transform((b.x1, b.y1)))
        print("legend block %d in data coords: x %.2f-%.2f threads, "
              "y %.0f-%.0f GB/s" % (i + 1, x0, x1, y0, y1))
    near = sorted((polyline_clearance(fig, ax, [(xs, ys, halo)])(boxes), label)
                  for label, xs, ys, halo in drawn)
    gap, label = near[0]
    if gap < LEG_MIN_GAP_IN:
        print("WARNING: the legend is %.1f pt from %s -- under the %.1f pt "
              "floor" % (gap * 72.0, label, LEG_CLEAR_PT))
    else:
        print("legend clear: nearest ink is %s, %.1f pt from the box "
              "(segments and marker radii tested, floor %.1f pt)"
              % (label, gap * 72.0, LEG_CLEAR_PT))
    return gap


def place_corner_zero(fig, ax):
    """Draw the single origin "0": right edge aligned with the y tick labels,
    top aligned with the x tick labels.  Anchored to the axes with the tick
    labels' own offsets, so it follows the box and every backend. [C22]
    """
    import matplotlib.transforms as mtransforms   # [C23]
    xt = [t for t in ax.xaxis.get_major_ticks() if t.label1.get_text()]
    yt = [t for t in ax.yaxis.get_major_ticks() if t.label1.get_text()]
    if not xt or not yt:
        return None
    ypad = yt[0].get_pad() + yt[0].get_tick_padding()
    xpad = xt[0].get_pad() + xt[0].get_tick_padding()
    off = mtransforms.ScaledTranslation(-ypad / 72, -xpad / 72, fig.dpi_scale_trans)
    t = ax.text(0, 0, "0", transform=ax.transAxes + off, ha="right", va="top",
                fontsize=yt[0].label1.get_fontsize(), color=INK, clip_on=False)
    print("corner 0 anchored at the axes corner, offsets %.1f pt left / %.1f pt "
          "down" % (ypad, xpad))
    return t


def footnote_paras(cfg, host, host_wr, dev, dev_wr, spec_cells):
    """The annotated render's footnotes, built from the frozen data and only
    from the series this figure draws. [C24]
    """
    h, d = cfg["host"], cfg["dev"]
    lo = min(v for _, v in host[h])
    hi = max(v for _, v in host[h])
    out = [
        "EVERY SERIES IS CROSS-AGENT: the line starts in somebody else's cache. "
        "The requester never moves -- the host curves issue from 16 physical "
        "cores of the local socket (LS), and the device has the one link, also on LS. "
        + cfg["note"],

        "Method: bw_run --repeat-with-setup, i.e. rounds of (16 holder cores "
        "re-dirty their share of the window, then the issuers touch it EXACTLY "
        "ONCE). Host curves: contiguous 1 MiB per holder, 16 MiB window. Device "
        "rules (2026-09-01): the SAME 16 holders own INTERLEAVED 1 KiB blocks "
        "of a 1 MiB window (host_dirty_shard, 64 KiB per core), so the device's "
        "linear walk snoops all 16 at once; with contiguous slices it snoops one "
        "core at a time and reads that one core's supply rate, 30.8 / 29.4 GB/s "
        "(c2c_bandwidth.md section 9). One pass per round is not a sampling "
        "choice: a cross-core read leaves an M line in S, so a second pass would "
        "measure a shared-line read under the M corner's name. Holders and "
        "issuers are disjoint PHYSICAL cores; an SMT sibling would share L1d and "
        "L2. Prefetchers off (MSR 0x1a4 = 0x2f), restored to the as-found 0x20.",

        "The read source is witnessed twice per host cell. The memory controller "
        "must read ~0 DRAM CAS per operation, and the per-core data-source "
        "counters must attribute the loads to another CORE: "
        "MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD for IntraC, and "
        "MEM_LOAD_L3_MISS_RETIRED.REMOTE_HITM/REMOTE_FWD for InterC, which is "
        "where a cross-socket forward lands because the XSNP events count only "
        "loads that stayed on package. Both are read as a SHARE of the loads "
        "whose source was identified: the kernel issues two 32 B loads per 64 B "
        "line and only the first is classified.",

        "%s R spans %.1f to %.0f GB/s over 1 to 16 issuer threads, median of 3 "
        "passes. The axis stops at 16 because the socket's other 16 physical "
        "cores are the holders." % (h, lo, hi),
    ]
    pts = host_wr.get(h)
    if pts:
        out.append("%s W: %.1f GB/s stored at %d threads, still climbing (the "
                   "16 issuers + 16 holders fill one socket, so this is a "
                   "LOWER bound). Write GB/s counts bytes STORED; an ordinary "
                   "store moves about three times that across the bus."
                   % (h, pts[-1][1], pts[-1][0]))
    if (d, "nc") in dev:
        gbs, kind, duty, hollow, source = dev[(d, "nc")]
        out.append("RdCurr (%s, the device on this path): %.1f GB/s (%s, duty "
                   "%.2f). The device has no thread count, so it has no x "
                   "position; each device rate is a horizontal rule at its own "
                   "height, named in the legend. This rule is SHORT-DASHED "
                   "because the point sits on our own two-port issue engine "
                   "(2 x 398 Mops/s at 400 MHz, one request per port per "
                   "cycle) rather than on the path: it is at 0.98 of the "
                   "generator's 796 Mops/s cap, so the plotted rate is a LOWER "
                   "bound on what the path can do. The duty is the per-task "
                   "programming gap on a 21 us pass; the rate is in the "
                   "hardware frame and does not carry it."
                   % (d, gbs, kind, duty))
    if (d, "shared") in dev:
        gbs, kind, duty, hollow, source = dev[(d, "shared")]
        out.append("RdShared, the same read with the device KEEPING the line: "
                   "%.1f GB/s (%s, duty %.2f), 6.1x below RdCurr. It is drawn "
                   "in the same hue and a LONG dash: same agent, same request, "
                   "different hint, and unlike RdCurr it is not a bound -- it "
                   "reaches 0.16 of the generator's cap, so the limit is the "
                   "device's own allocate-and-replace path (~128 Mops/s, one "
                   "install every 7.9 ns). That clamp does not depend on where "
                   "the line comes from: 127.2 / 127.3 / 127.3 Mops/s from "
                   "DRAM, a dirty host core and a clean host sharer "
                   "(rd_shared.md 4.3), and 127.8-128.7 across both holder "
                   "placements (c2c_bandwidth.md 7). The rule is frozen from "
                   "the contiguous-slice placement for that reason; the shard "
                   "placement was never swept with this hint. %s"
                   % (gbs, kind, duty,
                      "The data reached the device from the HOLDER'S CACHE "
                      "here (iMC read 0.008 CAS per op)."
                      if source == "holder-cache" else
                      "WHERE THE DATA CAME FROM IS DIFFERENT ON THIS PATH: "
                      "the far cell reads 1.00 read and 1.01 write CAS per "
                      "op, so a cross-socket ALLOCATING device read is served "
                      "by MEMORY, not by the far holder (c2c_bandwidth.md 7). "
                      "The rate is still the device's clamp; the source is "
                      "not the same as RdCurr's."))
    for opcode in DEV_WR_OPCODES:
        v = dev_wr.get(opcode, {}).get(d)
        if v is not None:
            out.append("%s %s: %.1f GB/s, shard placement, unpaced."
                       % (d, opcode, v))
    if spec_cells:
        out.append("gate SPEC_READ on %s: the far home issues a speculative "
                   "memory read in parallel with the snoop at low concurrency "
                   "(cas_rd/op 1.29 at 1 thread, 0.06 at 16) -- a property of "
                   "the path, not a bad cell."
                   % ", ".join("%s t%d" % c for c in spec_cells))
    out.append(
        "WHAT THIS FIGURE CANNOT SAY: anything about the OTHER holder "
        "placement -- one figure draws one path, so the near-versus-far "
        "comparison is the two path figures read together; and anything about "
        "the device's own near-versus-far difference, because both device read "
        "rules sit on our issue engine and bandwidth cannot separate two points "
        "that are both on the instrument. Latency is the axis that separates "
        "them, and that is the breakdown figure. Read and write share one y "
        "axis here, which is what the user asked for; on Path 1 that puts every "
        "series except the read curve inside the bottom fifth of the box, so "
        "their absolute values come from this text and not from the gridlines.")
    return out


def solve_axes(cfg, host, host_wr, dev, dev_wr):
    """Print the y-axis candidates instead of drawing (--solve)."""
    h, d = cfg["host"], cfg["dev"]
    ys = [v for _, v in host.get(h, [])] + [v for _, v in host_wr.get(h, [])]
    ys += [dev[(d, hint)][0] for hint, _, _ in DEV_RD_HINTS if (d, hint) in dev]
    ys += [vv[d] for vv in dev_wr.values() if d in vv]
    lo, hi = min(ys), max(ys)
    print("path %s: data spans %.2f .. %.2f GB/s (factor %.1f)"
          % (cfg["title"], lo, hi, hi / lo))
    for step in (20, 25, 40, 50, 100):
        top = math.ceil(hi / step) * step
        while (top - hi) / top < 0.12:          # >= 12 % headroom over the top
            top += step
        print("  gridline every %-4g -> Y_LIM %-6g ticks %s, headroom %.1f %%"
              % (step, top, list(range(0, int(top) + 1, step)),
                 100.0 * (top - hi) / top))
    print("  x: threads %s" % sorted(t for t, _ in host.get(h, [])))


# ════ drawing ════════════════════════════════════════════════════════════════

def draw_series(ax, cfg, host, host_wr, dev, dev_wr):
    """The seven series, in legend order.  Returns (handles, drawn), where
    drawn is [(label, xs, ys, halo_pt)] for the clearance checks."""
    h, d = cfg["host"], cfg["dev"]
    handles, drawn = [], []

    def curve(pts, colour, marker, filled, label):
        xs = [p[0] for p in pts]
        ys = [p[1] for p in pts]
        face = colour if filled else "white"
        ax.plot(xs, ys, color=colour, linewidth=HOST_LW, zorder=4)
        ax.plot(xs, ys, color=colour, marker=marker, markersize=HOST_MS,
                markerfacecolor=face, markeredgecolor=colour,
                markeredgewidth=D_MARKER_EDGE_LW, linestyle="none", zorder=5)
        handles.append(Line2D([], [], color=colour, linewidth=HOST_LW,
                              marker=marker, markersize=HOST_MS,
                              markerfacecolor=face, markeredgecolor=colour,
                              markeredgewidth=D_MARKER_EDGE_LW, label=label))
        drawn.append((label, xs, ys, HOST_MS / 2.0 + D_MARKER_EDGE_LW / 2.0))
        print("  %-16s %d points, %.1f .. %.1f GB/s"
              % (label, len(xs), min(ys), max(ys)))

    def rule(gbs, colour, dashes, label):
        ax.plot([X_LIM[0], X_LIM[1]], [gbs, gbs], color=colour,
                linewidth=DEV_LW, linestyle=(0.0, dashes), zorder=3)
        handles.append(Line2D([], [], color=colour, linewidth=DEV_LW,
                              linestyle=(0.0, dashes), label=label))
        drawn.append((label, [X_LIM[0], X_LIM[1]], [gbs, gbs], DEV_LW / 2.0))
        print("  %-16s %8.2f GB/s" % (label, gbs))

    curve(host[h], cfg["c_host_r"], "o", True, "%s R" % h)
    if host_wr.get(h):
        curve(host_wr[h], C_HOST_W, "s", False, "%s W" % h)
    for hint, label, dashes in DEV_RD_HINTS:
        row = dev.get((d, hint))
        if row is None:
            continue
        gbs, kind, duty, hollow, source = row
        rule(gbs, cfg["c_dev_r"], dashes, label)
        # The short dash means "lower bound": check it against the frozen row.
        want_bound = (hint == "nc")
        if (kind == "bound") != want_bound:
            print("  NOTE: %s is kind=%s but is drawn with the %s dash.  The "
                  "short dash means LOWER BOUND on this figure -- re-read the "
                  "docstring before shipping this render."
                  % (label, kind, "short" if want_bound else "long"))
        if source and source != "holder-cache":
            print("  NOTE: %s on %s was served by %s, not by the holder's "
                  "cache (cold-CAS ratio in data/device_marks.csv).  The "
                  "caption must say so." % (label, d, source))
    for opcode in DEV_WR_OPCODES:
        colour, dashes = DEV_WR_STYLE[opcode]
        v = dev_wr.get(opcode, {}).get(d)
        if v is not None:
            rule(v, colour, dashes, DEV_WR_DISPLAY.get(opcode, opcode))
    return handles, drawn


def style_axes(ax, y_ticks):
    """Fixed ticks; both "0" labels blank, one corner zero is drawn later. [C25]"""
    ax.xaxis.set_major_locator(FixedLocator(X_TICKS))
    ax.xaxis.set_major_formatter(
        FuncFormatter(lambda v, _: "" if v == 0 else "%d" % v))
    ax.xaxis.set_minor_locator(FixedLocator([]))
    ax.yaxis.set_major_locator(FixedLocator(y_ticks))
    ax.yaxis.set_major_formatter(
        FuncFormatter(lambda v, _: "" if v == 0 else "%d" % v))
    ax.yaxis.set_minor_locator(FixedLocator([]))
    ax.minorticks_off()
    ax.set_xlabel("Thread (#)", fontsize=FS_X_AXIS, color=INK, labelpad=-2)
    ax.set_ylabel("Achieved BW (GB/s)", fontsize=FS_Y_AXIS, color=INK,
                  labelpad=3)
    ax.tick_params(axis="x", labelsize=FS_X_TICK)
    ax.tick_params(axis="y", labelsize=FS_Y_TICK)
    frame_axes_design(ax)


def place_legend(fig, ax, cfg, handles, drawn):
    """The measured legend (size, shape) and its clearance report. [C27]"""
    leg_arts, leg_fs, leg_shape, leg_gap = autosize_legend(
        fig, ax, handles,
        polyline_clearance(fig, ax, [(xs, ys, halo)
                                     for _, xs, ys, halo in drawn]),
        loc=cfg["leg_loc"], ceiling=FS_LEG_CEIL,
        ncols=LEG_NCOLS, split_tops=LEG_SPLIT_TOPS,
        min_gap_in=LEG_MIN_GAP_IN, handle_pt=LEG_HANDLE_PT, order=row_major,
        legend_kw=LEG_PACK,
        debug=bool(os.environ.get("LEG_DEBUG")))
    print("  legend: %.1f pt (ceiling %.1f), %s, %.3f in of design-canvas "
          "daylight (%.1f pt) from the nearest line"
          % (leg_fs, FS_LEG_CEIL,
             ("one block, ncol %d" % leg_shape[1]) if leg_shape[0] == "one"
             else ("%d-col corner of %d + a 1-column tail under it"
                   % (leg_shape[1], leg_shape[2])),
             leg_gap, leg_gap * 72.0))
    report_legend_clear(fig, ax, leg_arts, drawn)


def draw(key, out_paths, annotated=False):
    """Render ONE path's figure (one box, one x axis, one y axis) to every
    path in out_paths.  annotated=True adds a title and footnotes."""
    cfg = PATHS[key]
    h = cfg["host"]
    host, dev = load_host(), load_device()
    host_wr, spec_cells = load_host_wr()
    dev_wr = load_device_wr()
    spec_cells = [c for c in spec_cells if c[0] == h]
    if h not in host:
        raise SystemExit("REFUSED: data/host_curves.csv has no %s row" % h)

    apply_design_rc()
    foot_lines = []
    if annotated:
        for para in footnote_paras(cfg, host, host_wr, dev, dev_wr, spec_cells):
            foot_lines.extend(textwrap.wrap(para, width=FOOTNOTE_WRAP))
    foot_h = (len(foot_lines) * TS_FOOT * 1.45 / 72.0 + 0.16) if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    fig_h = PLOT_H + foot_h + title_h
    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    fig.subplots_adjust(left=0.115, right=0.985,
                        top=1.0 - (title_h + D_TOP_PAD_IN) / fig_h,
                        bottom=(foot_h + BOTTOM_PAD_IN) / fig_h)
    ax.set_xlim(*X_LIM)
    ax.set_ylim(*cfg["y_lim"])
    ax.set_axisbelow(True)          # frame_axes_design() draws the grid, last

    handles, drawn = draw_series(ax, cfg, host, host_wr, dev, dev_wr)
    style_axes(ax, cfg["y_ticks"])

    # Margins BEFORE the legend: the legend is sized against the final box. [C26]
    fit_left_margin(fig, ax, pad_in=0.06)
    place_corner_zero(fig, ax)
    place_legend(fig, ax, cfg, handles, drawn)

    if annotated:
        fig.text(0.5, 1.0 - 0.10 / fig_h,
                 "%s — read and write bandwidth out of another core's L2"
                 % cfg["title"],
                 ha="center", va="top", fontsize=TS_TITLE, color=INK)
        fig.text(0.012, 0.012, "\n".join(foot_lines), ha="left", va="bottom",
                 fontsize=TS_FOOT, color=INK, linespacing=1.45)
    else:
        # The design canvas is frozen: asserted, not trusted.
        assert (round(FIG_W, 4), round(fig_h, 4)) == (FIG_W_DESIGN, FIG_H_PAIR), (
            "canvas %s x %s in != the frozen %s x %s in (PLOT_STYLE.md s1b)"
            % (FIG_W, fig_h, FIG_W_DESIGN, FIG_H_PAIR))
    bad = ink_overflow(fig)
    if bad:
        print("INK OVERFLOW: %s" % bad)
    for out_path in out_paths:
        os.makedirs(os.path.dirname(out_path), exist_ok=True)
        fig.savefig(out_path, dpi=300 if out_path.endswith(".png") else None)
        print("wrote %s  (%.3f x %.3f in), ink overflow %d"
              % (out_path, FIG_W, fig_h, len(bad)))
    plt.close(fig)
    print("")


def main(argv):
    ap = argparse.ArgumentParser(
        description="Draw the Path 1 and Path 3 saturation figures: one plot "
                    "per path, read and write on one axis.")
    ap.add_argument("--path", choices=sorted(PATHS), default=None,
                    help="draw one path only; default draws both")
    ap.add_argument("--solve", action="store_true",
                    help="print the axis candidates instead of drawing")
    a = ap.parse_args(argv)
    keys = [a.path] if a.path else sorted(PATHS)
    if a.solve:
        host, dev = load_host(), load_device()
        host_wr, _ = load_host_wr()
        dev_wr = load_device_wr()
        for key in keys:
            solve_axes(PATHS[key], host, host_wr, dev, dev_wr)
        return 0
    for key in keys:
        cfg = PATHS[key]
        # The render lands in its own path's directory; script and data stay here.
        stem = os.path.join(PLOTS, cfg["group"], "saturation",
                            cfg["stem"] + DEVRULES_SUFFIX)
        draw(key, [stem + ".pdf", stem + ".png"])
        draw(key, [stem + "_annotated.png"], annotated=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
