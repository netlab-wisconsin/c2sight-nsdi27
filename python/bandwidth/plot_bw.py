#!/usr/bin/env python3
"""plot_bw - saturation curves and summaries for a bw_sweep run.

File:        python/bandwidth/plot_bw.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Renders the figures for Goal 2 (bandwidth) from one bw_run CSV.

    SHARED Y AXIS is the hard rule here.  Every bandwidth panel in every figure
    uses the SAME set_ylim(0, YMAX_GIBS), computed once over every GiB/s series
    that gets drawn.  Rate panels share their own limit, latency panels theirs.
    Without this a DCOH-hit panel auto-scaled to its own maximum looks exactly
    like a cold-stream panel that is 10x slower, and the reader silently
    compares two different rulers.  The shared limit is printed on each panel.

    Encoding: colour = CXL.cache hint (nc / shared / owned / nc_push), marker +
    line style = the setup variant (cold stream / DCOH-warm / dirty host owner
    / remote-socket home).  Identity is therefore never colour-alone, which
    keeps the figures readable in greyscale and under colour-vision
    deficiency.  Host controls are always DASHED - "dashed means control".
    The categorical hues are the validated colourblind-safe set.

    An unmeasured field in the CSV is the empty string, and it is dropped, not
    drawn as zero: plotting a counter nobody measured as 0.0 invents a result.

Usage:
    python3 python/bandwidth/plot_bw.py --csv <run>/bw.csv --out-dir <run>/plots
"""
from __future__ import annotations

import argparse
import math
import os
import sys

import matplotlib
matplotlib.use("Agg")          # headless: no display on the test host
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import (parse_bw_csv, fmt_size,   # noqa: E402 (sys.path first)
                      restore_sigpipe, KiB)

DPI = 150
GRID_ALPHA = 0.3

# Validated colourblind-safe categorical slots (light surface).
C_BLUE, C_ORANGE, C_AQUA = "#2a78d6", "#eb6834", "#1baf7a"
C_YELLOW, C_MAGENTA, C_GREEN = "#eda100", "#e87ba4", "#008300"
C_VIOLET, C_RED = "#4a3aa7", "#e34948"
INK, INK_SOFT = "#0b0b0b", "#52514e"

# Colour carries the hint; it is stable for a case across every figure.
HINT_COLOR = {"nc": C_BLUE, "shared": C_ORANGE, "owned": C_AQUA,
              "nc_push": C_YELLOW}
HINT_ORDER = ["nc", "shared", "owned", "nc_push"]

# Marker + line style carry the setup variant, so two same-hint series in one
# panel stay distinguishable without colour.
VARIANT_STYLE = {
    "stream": ("o", "-"),      # cold stream, local home
    "dcoh":   ("s", "-"),      # device cache pre-warmed
    "dirty":  ("^", "-."),     # pinned host core left every line in M
    "remote": ("D", ":"),      # home on the far socket (adds UPI)
}

# Host controls: always dashed, distinct hues, no markers.
HOST_STYLE = {
    "host.dram_s1.local":   (C_GREEN,   (0, (6, 3))),
    "host.dram_s1.remote":  (C_VIOLET,  (0, (4, 2, 1, 2))),
    "host.hdm.read":        (C_MAGENTA, (0, (2, 2))),
    "host.device_held_line": (C_RED,    (0, (8, 2, 2, 2))),
}
HOST_FALLBACK = [(INK_SOFT, (0, (5, 2))), (C_RED, (0, (1, 2)))]

# Panel families for the size sweeps.  Each panel holds at most three series,
# which is what the categorical palette validates for cleanly.
FAMILIES = [
    ("Cold-stream reads, host DRAM (LS home)",
     ["device.RD_NC.host_dram.cold_stream",
      "device.RD_SHARED.host_dram.cold_stream",
      "device.RD_OWNED.host_dram.cold_stream"]),
    ("Device writes, host DRAM (LS home)",
     ["device.WR_NC.host_dram.stream",
      "device.WR_OWNED.host_dram.stream"]),
    ("DCOH-warm reads (device-cache hits)",
     ["device.RD_SHARED.host_dram.dcoh_hit",
      "device.RD_NC.host_dram.dcoh_hit"]),
    ("Dirty host owner / remote-socket home",
     ["device.RD_NC.host_M_dirty",
      "device.RD_SHARED.host_M_dirty",
      "device.RD_NC.host_dram_s0.cold_stream"]),
]
KNEE_CASES = ["device.RD_SHARED.knee_latency",
              "device.RD_OWNED.knee_latency",
              "device.RD_NC.knee_latency"]

LAT_KEYS = [("p50_issue_complete_ns", "p50", C_BLUE, "o"),
            ("p95_issue_complete_ns", "p95", C_ORANGE, "s"),
            ("p99_issue_complete_ns", "p99", C_AQUA, "^")]


# ---------------------------------------------------------------------------
# Classification
# ---------------------------------------------------------------------------

# Cases excluded from every figure, with the reason shown in summary.md.
#
# host.device_held_line: the device cache holds 256 KiB of host memory
# (see bw_dcoh_knee.png), but one host core's L2 is 2 MiB.  Any working
# set small enough for the device to still hold it is therefore far smaller
# than the reader's own private cache, so a streaming host read hits L1/L2 and
# never reaches the coherence fabric.  Measured: 1477 GiB/s over 128 KiB, i.e.
# ~185 GiB/s per thread - a private-cache number, not a CXL one.  Publishing it
# would put a bogus point on the shared axis and crush every real curve.
# The device-held regime is characterized by latency instead, not bandwidth.
EXCLUDED = {
    "host.device_held_line":
        "working set (128 KiB) is far below host L2 (2 MiB/core), so the "
        "reader hits its own private cache and never exercises the "
        "device-held coherence path - measures L1/L2 bandwidth, not CXL",
}


def is_excluded(case_name: str) -> bool:
    return case_name in EXCLUDED


def is_companion(case_name: str) -> bool:
    """'<case>#trace' / '<case>#pmon0' rows carry extra instrumentation that
    perturbs the rate, so they never join a bandwidth curve."""
    return "#" in case_name


def is_device(case_name: str) -> bool:
    return case_name.startswith("device.")


def is_host(case_name: str) -> bool:
    return case_name.startswith("host.")


def case_hint(case_name: str, csv_hint: str) -> str:
    up = case_name.upper()
    for hint in ("NC_PUSH", "SHARED", "OWNED", "NC"):
        if ("RD_" + hint) in up or ("WR_" + hint) in up:
            return hint.lower()
    h = (csv_hint or "").strip().lower()
    return h if h in HINT_COLOR else "nc"


def case_variant(case_name: str) -> str:
    low = case_name.lower()
    if "dcoh" in low:
        return "dcoh"
    if "dirty" in low:
        return "dirty"
    if "_s0" in low:
        return "remote"
    return "stream"


def device_style(case_name: str, csv_hint: str):
    marker, ls = VARIANT_STYLE[case_variant(case_name)]
    return HINT_COLOR.get(case_hint(case_name, csv_hint), INK_SOFT), marker, ls


# ---------------------------------------------------------------------------
# Data shaping
# ---------------------------------------------------------------------------

def _finite(val):
    return (isinstance(val, (int, float)) and not isinstance(val, bool)
            and math.isfinite(val))


class Series:
    """One case's (working set -> value) points for one metric."""

    def __init__(self, case, hint, better=max):
        self.case = case
        self.hint = hint
        self.pts = {}          # ws_bytes -> best value seen
        # Rates are better when higher, latencies when lower. A cell can be
        # retried after a reset, so "better" also picks the less-perturbed run.
        self.better = better

    def add(self, ws, val):
        if not _finite(ws) or not _finite(val) or ws <= 0:
            return
        ws = int(ws)
        if ws not in self.pts:
            self.pts[ws] = val
        else:
            self.pts[ws] = self.better(self.pts[ws], val)

    @property
    def xs(self):
        return sorted(self.pts)

    @property
    def ys(self):
        return [self.pts[x] for x in self.xs]

    def __len__(self):
        return len(self.pts)

    def best(self):
        if not self.pts:
            return None, None
        ws = max(self.pts, key=lambda k: self.pts[k])
        return self.pts[ws], ws


def collect(rows, key, keep=lambda name: True):
    """{case_name: Series} for one metric column, in first-seen order."""
    out = {}
    for r in rows:
        name = r.get("case", "")
        if not name or not keep(name):
            continue
        if name not in out:
            out[name] = Series(name, case_hint(name, r.get("hint", "")))
        out[name].add(r.get("working_set_bytes"), r.get(key))
    return {k: v for k, v in out.items() if len(v)}


def nice_ceil(value: float) -> float:
    """Round an axis maximum up to a readable number (1/1.5/2/2.5/3/4/5/6/8 x 10^k)."""
    if not _finite(value) or value <= 0:
        return 1.0
    exp = math.floor(math.log10(value))
    base = 10.0 ** exp
    for mult in (1, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10):
        if value <= mult * base * (1.0 + 1e-9):
            return mult * base
    return 10.0 * base


def fmt_lim(value: float) -> str:
    return ("%g" % value) if value < 1000 else ("%d" % round(value))


# ---------------------------------------------------------------------------
# Shared axis furniture
# ---------------------------------------------------------------------------

def shared_label(base, ymax, extra=""):
    """The shared limit rides in the axis LABEL.

    Every panel then states its scale where it can neither collide with the
    data nor with the title, and a reader comparing two panels sees the same
    string twice instead of having to check two tick columns.
    """
    return "%s  [shared 0-%s%s]" % (base, fmt_lim(ymax), extra)


def style_size_axis(ax, all_ws, ylabel, ymax, extra=""):
    ax.set_xscale("log", base=2)
    if all_ws:
        ax.set_xticks(sorted(all_ws))
        ax.set_xticklabels([fmt_size(w) for w in sorted(all_ws)])
    ax.set_xlabel("working set (bytes, log2)")
    ax.set_ylabel(shared_label(ylabel, ymax, extra), fontsize=9.5)
    ax.set_ylim(0, ymax)                      # THE shared scale
    ax.grid(True, alpha=GRID_ALPHA, linewidth=0.7)
    ax.set_axisbelow(True)
    ax.tick_params(labelsize=8.5)


def draw_host_refs(ax, host_series, ymax, label_side="left"):
    """Host controls as dashed horizontal reference lines.

    Only lines that fit inside the shared limit get an inline label; one that
    exceeds it is still drawn (clipped) and stays in the legend, so a control
    faster than the whole shared scale is never silently dropped.
    """
    handles = []
    fallback = list(HOST_FALLBACK)
    for name, ser in host_series.items():
        val, _ = ser.best()
        if val is None:
            continue
        if name in HOST_STYLE:
            color, dash = HOST_STYLE[name]
        else:
            # Only a host case bw_sweep does not know about lands here, so the
            # fallback list must not be drained by the known ones.
            color, dash = fallback.pop(0) if fallback else (INK_SOFT, (0, (5, 2)))
        ax.axhline(val, color=color, linestyle=dash, linewidth=1.6,
                   alpha=0.9, zorder=1)
        if val <= ymax:
            x = 0.01 if label_side == "left" else 0.99
            ax.text(x, val + 0.012 * ymax, "%s  %.1f" % (name, val),
                    transform=ax.get_yaxis_transform(),
                    ha="left" if label_side == "left" else "right",
                    va="bottom", fontsize=7, color=color)
        handles.append(Line2D([0], [0], color=color, linestyle=dash,
                              linewidth=1.6, label="%s (control)" % name))
    return handles


def grid_shape(n):
    if n <= 1:
        return 1, 1
    ncols = 2
    return int(math.ceil(n / float(ncols))), ncols


def panels_for(device_series):
    """(title, [case names present]) for each non-empty family, plus a
    catch-all so a case added to bw_sweep later still gets plotted."""
    used, out = set(), []
    for title, names in FAMILIES:
        present = [n for n in names if n in device_series]
        used.update(present)
        if present:
            out.append((title, present))
    leftover = [n for n in device_series if n not in used]
    if leftover:
        out.append(("Other device cases", leftover))
    return out


# ---------------------------------------------------------------------------
# Figures
# ---------------------------------------------------------------------------

def fig_size_lines(device_series, host_series, all_ws, ymax, path, logy=False):
    """Every case on ONE axis: bandwidth vs working set.

    fig_vs_size splits cases into themed panels, which is right for reading one
    theme at a time but makes it hard to see that ALL the device curves are
    flat and that they sit in two distinct bands. This puts them together.

    The linear version keeps the same 0..ymax shared scale as every other GiB/s
    figure, so heights stay comparable across the whole figure set. The log
    version plots the identical data over the identical range - it only changes
    how the axis is spaced - so the 7.6 / 23.7 / 125.5 GiB/s bands are all
    legible at once instead of the device curves being squashed by the host
    control.
    """
    if not device_series:
        print("[plot_bw] no device data -> skipping %s" % os.path.basename(path))
        return False
    fig, ax = plt.subplots(figsize=(10.4, 6.2))
    for name, ser in sorted(device_series.items()):
        color, marker, ls = device_style(name, ser.hint)
        ax.plot(ser.xs, ser.ys, color=color, marker=marker, linestyle=ls,
                linewidth=2.0, markersize=6.5, markeredgecolor="white",
                markeredgewidth=0.6, label=name, zorder=3)
    host_handles = draw_host_refs(ax, host_series, ymax)
    style_size_axis(ax, all_ws, "bandwidth (GiB/s)", ymax,
                    ", log y" if logy else "")
    if logy:
        ax.set_yscale("log")
        lo = min(v for s in device_series.values() for v in s.ys if v > 0)
        ax.set_ylim(max(lo * 0.55, 0.05), ymax)
        ax.grid(True, which="minor", alpha=GRID_ALPHA * 0.5, linewidth=0.5)
    handles, labels = ax.get_legend_handles_labels()
    for h in host_handles:
        handles.append(h)
        labels.append(h.get_label())
    ax.legend(handles, labels, fontsize=7.8, loc="center left",
              bbox_to_anchor=(1.01, 0.5), framealpha=0.9)
    ax.set_title("CXL.cache bandwidth vs working-set size — all cases"
                 + (" (log y)" if logy else ""), fontsize=12.5, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def fig_vs_size(device_series, host_series, all_ws, ymax, ylabel, title, path):
    panels = panels_for(device_series)
    if not panels:
        print("[plot_bw] no device data -> skipping %s" % os.path.basename(path))
        return False
    nrows, ncols = grid_shape(len(panels))
    fig, axarr = plt.subplots(nrows, ncols, figsize=(6.6 * ncols, 4.4 * nrows),
                              squeeze=False)
    axes_flat = [axarr[r][c] for r in range(nrows) for c in range(ncols)]
    drawn = []
    for ax, (fam_title, names) in zip(axes_flat, panels):
        for name in names:
            ser = device_series[name]
            color, marker, ls = device_style(name, ser.hint)
            ax.plot(ser.xs, ser.ys, color=color, marker=marker, linestyle=ls,
                    linewidth=1.8, markersize=6, markeredgecolor="white",
                    markeredgewidth=0.6, label=name, zorder=3)
        host_handles = draw_host_refs(ax, host_series, ymax)
        ax.set_title(fam_title, fontsize=10.5, color=INK)
        style_size_axis(ax, all_ws, ylabel, ymax)
        drawn.append((ax, host_handles))
    for ax in axes_flat[len(panels):]:
        ax.axis("off")
    for ax, host_handles in drawn:
        handles, labels = ax.get_legend_handles_labels()
        for h in host_handles:
            handles.append(h)
            labels.append(h.get_label())
        ax.legend(handles, labels, fontsize=7, loc="best", framealpha=0.85)
    fig.suptitle(title, fontsize=13, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.965))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def fig_case_summary(device_series, host_series, ymax, path):
    # The "@size" suffix is the working set where the case peaked. On a FLAT
    # curve that argmax is just where the noise happened to land, and printing
    # it invites the reader to believe the case prefers that size. Most device
    # curves here are flat to well under 1 % across a 32x size range, so only
    # label a size when the curve actually varies; otherwise say so.
    FLAT_PCT = 2.0
    entries = []
    for name, ser in list(device_series.items()) + list(host_series.items()):
        val, ws = ser.best()
        if val is None:
            continue
        ys = ser.ys
        if len(ys) < 2:
            tag = "@%s" % fmt_size(ws)
        elif min(ys) > 0 and (max(ys) - min(ys)) / min(ys) * 100.0 < FLAT_PCT:
            tag = "(flat over %s..%s)" % (fmt_size(min(ser.xs)),
                                          fmt_size(max(ser.xs)))
        else:
            tag = "@%s" % fmt_size(ws)
        entries.append((name, val, tag))
    if not entries:
        print("[plot_bw] no data -> skipping %s" % os.path.basename(path))
        return False
    entries.sort(key=lambda e: e[1])            # barh draws bottom-up
    height = max(3.2, 0.42 * len(entries) + 1.6)
    fig, ax = plt.subplots(figsize=(10.5, height))
    ypos = range(len(entries))
    colors, hatches = [], []
    for name, _, _ in entries:
        if is_host(name):
            colors.append(HOST_STYLE.get(name, (INK_SOFT, None))[0])
            hatches.append("//")                # controls stay visually apart
        else:
            colors.append(HINT_COLOR.get(case_hint(name, ""), INK_SOFT))
            hatches.append(None)
    bars = ax.barh(list(ypos), [e[1] for e in entries], height=0.66,
                   color=colors, edgecolor="white", linewidth=0.8, zorder=3)
    for bar, hatch in zip(bars, hatches):
        if hatch:
            bar.set_hatch(hatch)
    ax.set_yticks(list(ypos))
    ax.set_yticklabels(["%s  %s" % (e[0], e[2]) for e in entries],
                       fontsize=8)
    ax.set_xlim(0, ymax)                        # same shared GiB/s scale
    ax.set_xlabel(shared_label("best sustained bandwidth (GiB/s)", ymax,
                               ", same as bw_device_vs_size"))
    ax.grid(True, axis="x", alpha=GRID_ALPHA, linewidth=0.7)
    ax.set_axisbelow(True)
    for y, (_, val, _) in zip(ypos, entries):
        inside = val > 0.8 * ymax
        ax.text(val - 0.012 * ymax if inside else val + 0.012 * ymax, y,
                "%.1f" % val, va="center",
                ha="right" if inside else "left", fontsize=8,
                color="white" if inside else INK, zorder=4)
    handles = [Line2D([0], [0], color=HINT_COLOR[h], linewidth=6, label="hint %s" % h)
               for h in HINT_ORDER
               if any(not is_host(n) and case_hint(n, "") == h for n, _, _ in entries)]
    if host_series:
        handles.append(Line2D([0], [0], color=INK_SOFT, linewidth=6,
                              label="host control (hatched)"))
    ax.legend(handles=handles, fontsize=8, loc="lower right", framealpha=0.9)
    ax.set_title("Best sustained bandwidth per case", fontsize=12.5, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def case_dir(case_name: str) -> str:
    return "wr" if "WR_" in case_name.upper() else "rd"


def fig_dram_traffic(rows, path):
    """DRAM reads per device op vs working set, per cache hint.

    This is the host-cost figure.  A device request that misses everything
    costs exactly one DRAM CAS read; a request served out of the host's
    last-level cache costs none.  So cas_rd/op reads directly as "did this
    device access reach memory, or did the host cache absorb it".

    The result: RdOwn (ownership) installs the line in the HOST LLC and holds
    the whole working set there until it exceeds host L3, while RdCurr and
    RdShared always go to DRAM.  That means device ownership traffic consumes
    host cache capacity - the Goal-3 question - and the knee lands on the
    host's L3 size, not on any device-side structure.
    """
    ser = {}
    for r in rows:
        name = r.get("case", "")
        if not name.startswith(("llc.", "asym.")):
            continue
        notes = r.get("notes") or ""
        kv = dict(p.split("=", 1) for p in notes.split(";") if "=" in p)
        if "imc_cas_rd" not in kv:
            continue
        try:
            ops = float(r.get("completed_ops") or 0)
            cas = float(kv["imc_cas_rd"])
        except (TypeError, ValueError):
            continue
        if ops <= 0:
            continue
        hint = kv.get("_hint") or case_hint(name.upper().replace(
            "LLC.", "RD_").replace("ASYM.", "RD_"), r.get("hint", ""))
        ser.setdefault(hint, Series(hint, hint, min)).add(
            r.get("working_set_bytes"), cas / ops)
    ser = {k: v for k, v in ser.items() if len(v) >= 2}
    if not ser:
        print("[plot_bw] no iMC CAS rows -> skipping %s" % os.path.basename(path))
        return False

    all_ws = sorted({x for s in ser.values() for x in s.xs})
    fig, ax = plt.subplots(figsize=(9.4, 5.6))
    for hint, s in sorted(ser.items()):
        ax.plot(s.xs, s.ys, color=HINT_COLOR.get(hint, INK_SOFT),
                marker={"nc": "o", "shared": "s", "owned": "^"}.get(hint, "d"),
                linestyle="--" if hint == "nc" else "-",
                linewidth=2.2, markersize=7, markeredgecolor="white",
                markeredgewidth=0.6, label="device read, hint=%s" % hint,
                zorder=3)
    ax.axhline(1.0, color=INK_SOFT, linestyle=":", linewidth=1.2, zorder=1)
    ax.text(all_ws[0], 1.02, "1.0 = every device access reaches DRAM",
            fontsize=8, color=INK_SOFT, va="bottom")
    # The host L3 on this part (32-core Xeon Gold 6438Y+) is 60 MiB; the owned
    # curve crossing 0.5 right here is what identifies the structure.
    ax.axvline(60 * 1024 * 1024, color=INK_SOFT, linestyle="-.", linewidth=1.1,
               alpha=0.7, zorder=1)
    ax.text(60 * 1024 * 1024, 0.06, " host L3 = 60 MiB", fontsize=8,
            color=INK_SOFT, rotation=90, va="bottom")
    style_size_axis(ax, all_ws, "DRAM read CAS per device op", 1.15,
                    ", 0 = absorbed by host cache")
    ax.legend(fontsize=8.5, loc="center left", framealpha=0.85)
    ax.set_title("Where a device read is served: host LLC vs DRAM",
                 fontsize=12, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def fig_knee(rows, path):
    """DCOH capacity knee, as SERIALIZED per-op latency vs working set.

    Serialized means one outstanding request, so fpga_cycles/ops IS the per-op
    latency, exact at any size and with no per-task ramp inside the measured
    window.  That is what makes this the cleanest view of the knee.

    CORRECTED 2026-08-07 - this docstring used to claim "open-loop bandwidth
    cannot resolve this knee, below 2 MiB the cell is host-requeue bound".
    That was wrong, and it conflated two things: sizing the ALLOCATION below
    2 MiB does wreck the cell (4 KiB pages, scattered PA), but sizing only the
    WALKED WINDOW does not.  bw_window_bend.png resolves the same knee in open
    loop as a 2.17x cliff at 256 KiB, on an allocation pinned at >= 2 MiB.  The
    two figures are complementary, not substitutes: this one is exact at every
    size; that one shows the knee in throughput and, from its own left half,
    re-measures the ramp constant (window_bend.md section 3).

    The 'nc' curve is the control that makes this figure an argument rather than
    a picture: RdCurr never allocates in the DCOH, so it must stay flat while
    the allocating hints fall.  A drop shared by all three curves would mean an
    artifact; a drop only in shared/owned is device caching.  NOTE that this
    subtractive reading is valid HERE (serialized: no ramp) but NOT on the
    open-loop bend figure, where the ramp tax scales with each hint's own
    latency - see fig_window_bend.
    """
    ser = {}
    for r in rows:
        name = r.get("case", "")
        if is_companion(name) or "knee_latency" not in name:
            continue
        mops, ws = r.get("complete_mops"), r.get("working_set_bytes")
        if not _finite(mops) or not mops or not _finite(ws) or ws <= 0:
            continue
        if name not in ser:
            ser[name] = Series(name, case_hint(name, r.get("hint", "")), min)
        ser[name].add(ws, 1000.0 / float(mops))     # Mops/s -> ns per op
    if not ser:
        print("[plot_bw] no knee_latency rows -> skipping %s"
              % os.path.basename(path))
        return False, 0.0

    ymax = nice_ceil(max(max(s.ys) for s in ser.values()) * 1.08)
    all_ws = sorted({x for s in ser.values() for x in s.xs})

    fig, ax = plt.subplots(figsize=(9.4, 5.6))
    for name, s in ser.items():
        color, marker, ls = device_style(name, s.hint)
        is_ctrl = case_hint(name, s.hint) == "nc"
        ax.plot(s.xs, s.ys, color=color, marker=marker,
                linestyle=(0, (2, 2)) if is_ctrl else ls,
                linewidth=2.4 if not is_ctrl else 1.8, markersize=7,
                markeredgecolor="white", markeredgewidth=0.6,
                label=name + ("  (control: never allocates)" if is_ctrl else ""),
                zorder=3)
    style_size_axis(ax, all_ws, "serialized latency (ns/op)", ymax,
                    ", lower = device cache hit")
    ax.legend(fontsize=8, loc="best", framealpha=0.85)
    ax.set_title("DCOH capacity knee: per-op latency vs working set "
                 "(1 outstanding request)", fontsize=12, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True, ymax


def collect_window(rows):
    """{case: Series(ws -> complete_mops)} for the windowed open-loop cells.
    Shared by the bend and drain-fit figures."""
    ser = {}
    for r in rows:
        name = r.get("case", "")
        if is_companion(name) or ".window_stream" not in name:
            continue
        mops, ws = r.get("complete_mops"), r.get("working_set_bytes")
        if not _finite(mops) or mops <= 0 or not _finite(ws) or ws <= 0:
            continue
        if name not in ser:
            ser[name] = Series(name, case_hint(name, r.get("hint", "")))
        ser[name].add(ws, mops)
    return ser


def fig_window_bend(rows, path):
    """Open-loop transaction rate vs WALKED window, 4 KiB .. 64 MiB.

    This is the bend figure: inside the 256 KiB device cache, passes 2..N are
    hits and the rate rides near the 400 Mops/s generator ceiling; above it,
    every access allocates and the rate falls to the ~127 Mops/s DCOH
    allocation floor.  The x span is what makes the bend visible - the
    STREAM_LADDER figures start at 2 MiB, entirely on the flat side.

    Frame: y is complete_mops, the HARDWARE frame (engine-busy PLD cycles
    only).  Wall-frame GiB/s is meaningless below ~192 KiB (host-requeue duty
    collapses, README §4 item 2), which is exactly why these cases are barred
    from the shared-axis bandwidth figures and drawn here instead.  This
    panel therefore carries its own y limit, stated in the label like every
    other figure - it shares no axis because it shares no frame.

    READING THE LEFT HALF.  Every curve droops below ~256 KiB, and the droop
    is NOT a common-mode artifact to be subtracted away.  It is the per-task
    RAMP already established in dcoh_hit.md section 4: the generator has no
    address wrap, so a task cannot outlive its window and pays one full per-op
    latency L on top of its N issue cycles - cycles/task = (N-1) + L.  The tax
    is therefore L/N, proportional to *that hint's own latency*.  nc droops
    hardest (L = 461 ns, always DRAM); a device-cache hit costs L = 120 ns.
    So `shared`/`owned` sitting ABOVE `nc` below the capacity edge is itself
    the device-cache signature, and the crossover marks the edge.
    bw_window_drain_fit.png fits L on this axis.
    """
    ser = collect_window(rows)
    if not ser:
        print("[plot_bw] no window_stream rows -> skipping %s"
              % os.path.basename(path))
        return False

    all_ws = sorted({x for s in ser.values() for x in s.xs})
    ymax = nice_ceil(max(max(s.ys) for s in ser.values()) * 1.1)
    fig, ax = plt.subplots(figsize=(10.4, 6.0))

    # Anchors from settled results, drawn under the data: the generator's own
    # issue ceiling (400 MHz x 1 op/cycle) and the DCOH allocation rate
    # (rd_shared.md §2).  The bend is the curve moving between them.
    ax.axhline(400.0, color=INK_SOFT, linestyle=":", linewidth=1.2, zorder=1)
    ax.text(all_ws[0], 404, "TGEN issue ceiling 400 Mops/s", fontsize=8,
            color=INK_SOFT, va="bottom")
    ax.axhline(127.7, color=INK_SOFT, linestyle=":", linewidth=1.2, zorder=1)
    ax.text(all_ws[0], 131, "DCOH allocation rate 127.7", fontsize=8,
            color=INK_SOFT, va="bottom")
    # Geometry from the IP User Guide p14 (Type 2 DCOH: host cache 128KB per
    # slice = 512 sets x 4 ways x 64B) with NUM_OF_SLICES=2 in our build.
    # Naming the associativity on the figure matters: the cliff is only one
    # way wide, and a uniform linear walk is what compresses it to a step.
    ax.axvline(256 * KiB, color=INK_SOFT, linestyle="-.", linewidth=1.1,
               alpha=0.7, zorder=1)
    ax.text(256 * KiB, 0.02 * ymax,
            " device cache = 256 KiB  (2 slices x 512 sets x 4 ways)",
            fontsize=8, color=INK_SOFT, rotation=90, va="bottom")

    # `owned` coincides with `shared` to 4 significant figures below the
    # capacity edge (no hint asymmetry inside the device cache), so a solid
    # line would hide it completely and the reader would lose a whole series.
    # Draw it last, dashed and on top: coincidence then reads as green
    # dashes ON orange, and the divergence above the edge is still visible.
    order = sorted(ser, key=lambda n: (case_hint(n, ser[n].hint) == "owned",
                                       n))
    for name in order:
        s = ser[name]
        hint = case_hint(name, s.hint)
        color, marker, _ = device_style(name, s.hint)
        note = ""
        if hint == "nc":
            ls, lw, note = (0, (2, 2)), 1.8, "  (control: never allocates)"
        elif hint == "owned":
            ls, lw, note = (0, (7, 5)), 2.0, "  (on top; == shared below edge)"
        else:
            ls, lw = "-", 2.6
        ax.plot(s.xs, s.ys, color=color, linestyle=ls, linewidth=lw,
                zorder=3 if hint != "owned" else 5, label=name + note)
        for x in s.xs:
            ax.plot([x], [s.pts[x]], color=color, marker=marker,
                    markersize=7, linestyle="none",
                    markerfacecolor=color, markeredgecolor="white",
                    markeredgewidth=0.6,
                    zorder=4 if hint != "owned" else 6)
    handles, labels = ax.get_legend_handles_labels()
    style_size_axis(ax, all_ws, "completed transactions (Mops/s)", ymax)
    # This figure is hardware-frame and deliberately NOT on the shared rate
    # scale (its cases are barred from those figures - see head() in main),
    # so overwrite the "shared" wording style_size_axis stamped on.
    ax.set_ylabel("completed transactions (Mops/s)  "
                  "[hardware frame, own scale 0-%s]" % fmt_lim(ymax),
                  fontsize=9.5)
    # Tick only the power-of-two rungs; the off-power bend-resolving points
    # (192K, 384K) stay plotted but unlabelled - their labels collide with
    # the 256K/512K neighbours on a log2 axis.
    ticks = [w for w in all_ws if w & (w - 1) == 0]
    ax.set_xticks(ticks)
    ax.set_xticklabels([fmt_size(w) for w in ticks])
    ax.set_xlabel("walked window (bytes, log2) - allocation always >= 2 MiB")
    ax.legend(handles, labels, fontsize=8, loc="center right", framealpha=0.9)
    ax.set_title("Open-loop rate vs walked window: the device-cache bend",
                 fontsize=12.5, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def fit_drain(ser, max_ws=256 * 1024):
    """Least-squares fit of the per-task ramp model, per case.

    Same model as dcoh_hit.md section 4 (hw_seconds = ntasks*ramp +
    ops*interval), driven from the other axis: there the task SPLIT varies at
    a fixed window, here the WINDOW varies so N is the sweep variable.  One
    TGEN task walks N lines and cannot outlive its window (no address wrap),
    so it issues N requests one per PLD cycle and pays one full latency L for
    the last response before reporting:

        cycles/task = (N - 1) * t_iss + L      ->      ns/op = t_iss + (L - t_iss)/N

    Regressing ns/op on 1/N therefore recovers BOTH the issue interval
    (intercept, which must come out at one PLD cycle = 2.500 ns if the model
    is right) and the exposed per-op latency L (slope + intercept).  Only
    windows <= max_ws are used: above the capacity edge the working set stops
    fitting the device cache and L is no longer a constant.

    Returns {case: (t_iss_ns, L_ns, [(N, measured_ns, model_ns), ...])}.
    """
    out = {}
    for name, s in ser.items():
        pts = [(x // 64, 1000.0 / s.pts[x]) for x in s.xs
               if x <= max_ws and s.pts[x] > 0]
        if len(pts) < 3:
            continue
        xs = [1.0 / n for n, _ in pts]
        ys = [y for _, y in pts]
        k = len(xs)
        sx, sy = sum(xs), sum(ys)
        den = k * sum(x * x for x in xs) - sx * sx
        if abs(den) < 1e-18:
            continue
        slope = (k * sum(x * y for x, y in zip(xs, ys)) - sx * sy) / den
        icpt = (sy - slope * sx) / k
        lat = slope + icpt
        out[name] = (icpt, lat,
                     [(n, y, icpt + (lat - icpt) / n) for n, y in pts])
    return out


def fig_window_drain_fit(rows, path):
    """Linearised drain model: ns/op against 1/N, small windows only.

    The bend figure shows the left-hand droop; this one explains it and turns
    it into a measurement.  If the drain model holds, each hint's points fall
    on a straight line whose INTERCEPT is the issue interval (must land on one
    PLD cycle, 2.500 ns - a parameter we already know independently, so it is
    a check and not a fit) and whose value at 1/N -> 1 is the exposed per-op
    latency L.

    That makes a small-window open-loop sweep an exact latency probe: no
    serialized run, no trace ring (which starves DONE beats at saturation
    anyway, README §4 item 1).  L for an allocating hint below the capacity
    edge should reproduce the device-internal hit latency D_int.
    """
    ser = collect_window(rows)
    fits = fit_drain(ser)
    if not fits:
        print("[plot_bw] no window_stream rows -> skipping %s"
              % os.path.basename(path))
        return False

    fig, ax = plt.subplots(figsize=(9.6, 6.0))
    # `owned` lies exactly on `shared` here too; draw it last as a ringed
    # open marker so both series stay readable where they coincide.
    order = sorted(fits, key=lambda n: (case_hint(n, ser[n].hint) == "owned",
                                        n))
    for name in order:
        t_iss, lat, pts = fits[name]
        hint = case_hint(name, ser[name].hint)
        color, marker, _ = device_style(name, ser[name].hint)
        xs = [1.0 / n for n, _, _ in pts]
        ax.plot(xs, [m for _, _, m in pts], color=color,
                linestyle=(0, (7, 5)) if hint == "owned" else "-",
                linewidth=1.4, alpha=0.75 if hint == "owned" else 0.55,
                zorder=5 if hint == "owned" else 2)
        ax.plot(xs, [y for _, y, _ in pts], color=color, marker=marker,
                linestyle="none",
                markersize=10 if hint == "owned" else 7.5,
                markerfacecolor="none" if hint == "owned" else color,
                markeredgecolor=color if hint == "owned" else "white",
                markeredgewidth=1.6 if hint == "owned" else 0.6,
                zorder=6 if hint == "owned" else 4,
                label="%s   L = %.0f ns%s"
                      % (hint, lat,
                         "  (rings; == shared)" if hint == "owned" else ""))
    # The intercept is the model's own falsifier: it is not free, it must be
    # one PLD cycle. Draw where that is, labelled on the empty right side.
    ax.axhline(2.5, color=INK_SOFT, linestyle=":", linewidth=1.2, zorder=1)
    ax.text(0.99, 2.5, "1 PLD cycle = 2.500 ns — the intercept every fit must hit  ",
            transform=ax.get_yaxis_transform(), ha="right", va="bottom",
            fontsize=8, color=INK_SOFT)
    ax.set_xlabel("1 / N        (N = lines walked per task = window / 64 B)")
    ax.set_ylabel("hardware-frame service interval (ns per op)", fontsize=9.5)
    ax.set_xlim(left=0)
    ax.set_ylim(bottom=0)
    ax.grid(True, alpha=GRID_ALPHA, linewidth=0.7)
    ax.set_axisbelow(True)
    ax.tick_params(labelsize=8.5)
    sub = ",  ".join("%s: intercept %.3f ns" %
                     (case_hint(n, ser[n].hint), fits[n][0])
                     for n in sorted(fits))
    ax.legend(fontsize=8.5, loc="upper left", framealpha=0.9,
              title="markers = measured, line = model", title_fontsize=8)
    ax.set_title("Per-task ramp on the window axis: ns/op = t_iss + L/N   (windows <= 256 KiB)\n"
                 + sub, fontsize=11, color=INK)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI, bbox_inches="tight")
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True


def fig_latency(rows, path):
    per_case = {}
    for r in rows:
        name = r.get("case", "")
        if not name:
            continue
        ws = r.get("working_set_bytes")
        if not _finite(ws) or ws <= 0:
            continue
        for key, _, _, _ in LAT_KEYS:
            val = r.get(key)
            # A zero percentile means the trace window paired NO ops, not that
            # the hardware answered instantly. On this bitstream that is the
            # normal outcome under load: traffic_generator_axi.sv pushes at most
            # one trace beat per cycle with ISSUE ahead of DONE in the priority
            # chain, so at saturation (measured ar_valid = 0.999) an AR is
            # accepted almost every cycle and the DONE beats are starved out.
            # Nothing pairs, so there is no latency to report. Plotting these as
            # 0 ns would invent a result.
            if not _finite(val) or val <= 0.0:
                continue
            slot = per_case.setdefault(name, {})
            pts = slot.setdefault(key, {})
            if int(ws) not in pts or val < pts[int(ws)]:
                pts[int(ws)] = val          # keep the cleanest of any retries
    if not per_case:
        print("[plot_bw] no row carries a usable issue->complete percentile "
              "(the TGEN trace ring starves DONE beats at saturation) -> "
              "skipping %s" % os.path.basename(path))
        print("[plot_bw]   per-op latency for these cases is measured instead "
              "by the serialized ladder in bw_dcoh_knee.png")
        return False, None

    ymax_raw = max(v for slots in per_case.values()
                   for pts in slots.values() for v in pts.values())
    ymax = nice_ceil(ymax_raw * 1.05)
    names = sorted(per_case)
    widest = max(len({w for pts in slots.values() for w in pts})
                 for slots in per_case.values())

    if widest < 2:
        # Trace companions normally run at one plateau size per case, so a
        # "curve" would be a single dot.  A grouped bar reads the p50/p95/p99
        # tail spread directly, which is the point of this figure.
        fig = _latency_bars(per_case, names, ymax)
    else:
        fig = _latency_curves(per_case, names, ymax)
    # Deliberately NOT "under load": the only rows that survive here are the
    # serialized companions. Under an open-loop stream the trace ring starves
    # DONE beats (one beat/cycle, ISSUE first in the priority chain), so nothing
    # pairs and those rows are dropped above. Calling this "under load" would
    # attribute queueing to numbers taken at one outstanding request.
    fig.suptitle("Device issue -> complete percentiles "
                 "(TGEN trace, serialized companions - 1 outstanding request)",
                 fontsize=12.5, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.95))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    print("[plot_bw] wrote %s" % path)
    return True, ymax


def _latency_bars(per_case, names, ymax):
    height = max(3.4, 0.62 * len(names) + 1.8)
    fig, ax = plt.subplots(figsize=(10.5, height))
    bar_h = 0.24
    for slot, (key, label, color, _) in enumerate(LAT_KEYS):
        ys, vals = [], []
        for i, name in enumerate(names):
            pts = per_case[name].get(key)
            if not pts:
                continue
            ys.append(i + (1 - slot) * bar_h)
            vals.append(pts[max(pts)])       # largest working set measured
        if not ys:
            continue
        ax.barh(ys, vals, height=bar_h * 0.92, color=color, label=label,
                edgecolor="white", linewidth=0.6, zorder=3)
        for y, v in zip(ys, vals):
            ax.text(v + 0.008 * ymax, y, "%.0f" % v, va="center", ha="left",
                    fontsize=7.5, color=INK, zorder=4)
    ax.set_yticks(range(len(names)))
    ax.set_yticklabels(names, fontsize=8)
    ax.set_xlim(0, ymax)
    ax.set_xlabel(shared_label("issue -> complete (ns)", ymax))
    ax.grid(True, axis="x", alpha=GRID_ALPHA, linewidth=0.7)
    ax.set_axisbelow(True)
    ax.invert_yaxis()
    ax.legend(fontsize=8.5, loc="lower right", framealpha=0.9)
    return fig


def _latency_curves(per_case, names, ymax):
    all_ws = sorted({w for slots in per_case.values()
                     for pts in slots.values() for w in pts})
    nrows, ncols = grid_shape(len(names))
    fig, axarr = plt.subplots(nrows, ncols, figsize=(6.6 * ncols, 4.2 * nrows),
                              squeeze=False)
    axes_flat = [axarr[r][c] for r in range(nrows) for c in range(ncols)]
    for ax, name in zip(axes_flat, names):
        slots = per_case[name]
        for key, label, color, marker in LAT_KEYS:
            pts = slots.get(key)
            if not pts:
                continue
            xs = sorted(pts)
            ax.plot(xs, [pts[x] for x in xs], color=color, marker=marker,
                    linestyle="-", linewidth=1.8, markersize=6,
                    markeredgecolor="white", markeredgewidth=0.6,
                    label=label, zorder=3)
        ax.set_title(name, fontsize=10, color=INK)
        style_size_axis(ax, all_ws, "issue -> complete (ns)", ymax)
        ax.legend(fontsize=7.5, loc="best", framealpha=0.85)
    for ax in axes_flat[len(names):]:
        ax.axis("off")
    return fig


# ---------------------------------------------------------------------------
# summary.md
# ---------------------------------------------------------------------------

def write_summary(path, csv_path, rows, gibs, mops, host_gibs, host_mops,
                  ymax_gibs, ymax_mops, ymax_lat, no_data):
    lines = ["# Bandwidth sweep summary", ""]
    lines.append("Source CSV: `%s`" % csv_path)
    lines.append("")
    lines.append("Rows parsed: %d (%d device, %d host control, %d companion)"
                 % (len(rows),
                    sum(1 for r in rows if is_device(r["case"])
                        and not is_companion(r["case"])),
                    sum(1 for r in rows if is_host(r["case"])
                        and not is_companion(r["case"])),
                    sum(1 for r in rows if is_companion(r["case"]))))
    lines += ["", "## Shared axis limits", "",
              "Every panel of a kind uses the identical limit, so bar heights "
              "and curve heights are comparable across all figures.", "",
              "| panel kind | shared limit |", "|---|---|",
              "| bandwidth (GiB/s) | 0 - %s |" % fmt_lim(ymax_gibs),
              "| rate (Mops/s) | 0 - %s |" % fmt_lim(ymax_mops),
              "| latency (ns) | %s |" % ("0 - %s" % fmt_lim(ymax_lat)
                                         if ymax_lat else "no latency rows"),
              ""]
    lines += ["## Best per case", "",
              "| case | kind | points | best GiB/s | at | best Mops/s | at |",
              "|---|---|---:|---:|---|---:|---|"]
    names = list(gibs) + [n for n in host_gibs if n not in gibs]
    for name in names:
        ser_g = gibs.get(name) or host_gibs.get(name)
        ser_m = mops.get(name) or host_mops.get(name)
        gv, gw = ser_g.best() if ser_g else (None, None)
        mv, mw = ser_m.best() if ser_m else (None, None)
        lines.append("| `%s` | %s | %d | %s | %s | %s | %s |" % (
            name, "host control" if is_host(name) else "device",
            len(ser_g) if ser_g else 0,
            "%.2f" % gv if gv is not None else "-",
            fmt_size(gw) if gw else "-",
            "%.2f" % mv if mv is not None else "-",
            fmt_size(mw) if mw else "-"))
    lines.append("")
    if no_data:
        elsewhere, missing = [], []
        for n in sorted(no_data):
            if "knee_latency" in n:
                elsewhere.append((n, "plotted in bw_dcoh_knee.png "
                                     "(serialized latency, not bandwidth)"))
            elif ".window_stream" in n:
                elsewhere.append((n, "plotted in bw_window_bend.png "
                                     "(hardware-frame rate; wall-frame GiB/s "
                                     "is host-requeue-bound below ~192 KiB)"))
            elif n.startswith(("llc.", "asym.")):
                elsewhere.append((n, "plotted in bw_dram_traffic.png "
                                     "(iMC CAS per op, not bandwidth)"))
            elif n in EXCLUDED:
                elsewhere.append((n, "EXCLUDED - " + EXCLUDED[n]))
            else:
                missing.append(n)
        if elsewhere:
            lines += ["## Cases carried by another figure", "",
                      "These have data, just not on a bandwidth axis:", "",
                      "| case | where |", "|---|---|"]
            lines += ["| `%s` | %s |" % (n, why) for n, why in elsewhere]
            lines.append("")
        if missing:
            lines += ["## Cases with no plottable data", "",
                      "Every row lacked a usable working set or rate "
                      "(unmeasured fields are dropped, never plotted as "
                      "zero):", ""]
            lines += ["- `%s`" % n for n in missing]
            lines.append("")
    with open(path, "w") as f:
        f.write("\n".join(lines))
    print("[plot_bw] wrote %s" % path)


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def main(argv=None) -> int:
    restore_sigpipe()
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True, help="bw.csv from bw_sweep / bw_run")
    ap.add_argument("--out-dir", required=True, help="directory for the PNGs")
    args = ap.parse_args(argv)

    if not os.path.exists(args.csv):
        print("[plot_bw] ERROR: no such CSV: %s" % args.csv)
        return 1
    rows = parse_bw_csv(args.csv)
    rows = [r for r in rows if r.get("case")]
    if not rows:
        print("[plot_bw] %s has no data rows (empty or header only); "
              "nothing to plot" % args.csv)
        return 0

    os.makedirs(args.out_dir, exist_ok=True)

    def head(name):
        # knee_latency cells run SERIALIZED (one outstanding request), so their
        # throughput is ~0.5 GiB/s by construction and means nothing as a
        # bandwidth point. They belong to the latency figure only.
        #
        # window_stream cells below 2 MiB have wall-frame duty as low as ~0.05
        # (host requeue between tiny tasks), so their equiv_gibs is harness
        # overhead, not bandwidth. They are plotted hardware-frame only, in
        # bw_window_bend.png.
        return (is_device(name) and not is_companion(name)
                and not is_excluded(name) and "knee_latency" not in name
                and ".window_stream" not in name)

    def ctrl(name):
        return (is_host(name) and not is_companion(name)
                and not is_excluded(name))

    gibs = collect(rows, "equiv_gibs", head)
    mops = collect(rows, "complete_mops", head)
    host_gibs = collect(rows, "equiv_gibs", ctrl)
    host_mops = collect(rows, "complete_mops", ctrl)

    # ONE limit per unit, over every series that will actually be drawn.
    all_g = [v for s in list(gibs.values()) + list(host_gibs.values())
             for v in s.ys]
    all_m = [v for s in list(mops.values()) + list(host_mops.values())
             for v in s.ys]
    ymax_gibs = nice_ceil(max(all_g) * 1.05) if all_g else 1.0
    ymax_mops = nice_ceil(max(all_m) * 1.05) if all_m else 1.0
    all_ws_g = sorted({w for s in gibs.values() for w in s.xs})
    all_ws_m = sorted({w for s in mops.values() for w in s.xs})

    print("[plot_bw] shared limits: %s GiB/s, %s Mops/s"
          % (fmt_lim(ymax_gibs), fmt_lim(ymax_mops)))

    out = lambda n: os.path.join(args.out_dir, n)   # noqa: E731
    fig_vs_size(gibs, host_gibs, all_ws_g, ymax_gibs, "bandwidth (GiB/s)",
                "CXL.cache device bandwidth vs working-set size",
                out("bw_device_vs_size.png"))
    fig_vs_size(mops, host_mops, all_ws_m, ymax_mops,
                "completed transactions (Mops/s)",
                "CXL.cache device transaction rate vs working-set size",
                out("bw_mops_vs_size.png"))
    fig_case_summary(gibs, host_gibs, ymax_gibs, out("bw_case_summary.png"))
    fig_size_lines(gibs, host_gibs, all_ws_g, ymax_gibs,
                   out("bw_size_lines.png"))
    fig_size_lines(gibs, host_gibs, all_ws_g, ymax_gibs,
                   out("bw_size_lines_log.png"), logy=True)
    fig_knee(rows, out("bw_dcoh_knee.png"))
    fig_window_bend(rows, out("bw_window_bend.png"))
    fig_window_drain_fit(rows, out("bw_window_drain_fit.png"))
    fig_dram_traffic(rows, out("bw_dram_traffic.png"))
    _, ymax_lat = fig_latency(rows, out("bw_latency_under_load.png"))

    seen = {r["case"] for r in rows}
    plotted = set(gibs) | set(host_gibs) | set(mops) | set(host_mops)
    no_data = {n for n in seen if not is_companion(n)} - plotted

    write_summary(out("summary.md"), args.csv, rows, gibs, mops,
                  host_gibs, host_mops, ymax_gibs, ymax_mops, ymax_lat, no_data)
    return 0


if __name__ == "__main__":
    sys.exit(main())
