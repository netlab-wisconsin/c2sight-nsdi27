#!/usr/bin/env python3
"""
plot_sfb_slope -- FIGURE B of ldir_sf_busy, the main conclusion figure
("sfb_victim_slope"): when the snoop filter at CHA X victimises an entry, does
the bystander pay for it on its CRITICAL PATH, and does the price depend on
WHOSE entry got back-invalidated -- a host core's L2, or the CXL device's DCOH?

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md  v2, §5.2 (derived quantities),
                                              §6 V2/V3/V6, §7 (schema 5), §7.5
Results owner:
  doc/opened_issues/ldir_sf_busy/README.md

WHAT IS PLOTTED.  ds §5.2 names two derived quantities as THE result of this
experiment, not as corroboration:

    p50_ns_per_evict  = Δ p50            / Δ(SF_EVICTION rate)   <- top axis
    tor_ns_per_evict  = Δ TOR occupancy  / Δ(SF_EVICTION rate)   <- bottom axis

Each is a SLOPE, one per `victim_owner`, and ds §6 V2 reads the experiment off
the ratio of the two slopes on the top axis:

  - p50_ns_per_evict(dev) clearly above p50_ns_per_evict(host), tracking the
    same ratio the bottom axis shows  ->  the SF's alloc+victim path is
    SERIALISED, and a bystander pays X ns per eviction more when the victim is
    the device's entry (a back-invalidate over the CXL link) than when it is a
    core's (one mesh hop).
  - both slopes equal inside their intervals (or both ~0), with only the
    bottom axis splitting  ->  the back-invalidate is POSTED: its length lands
    in TOR occupancy and never on the bystander's critical path.

Both outcomes are results.  The figure exists to separate them, so the
INTERVAL matters as much as the slope, and it is printed next to it.

x IS THE EVICTION RATE, NOT THE BANDWIDTH.  Figure A (plot_sfb.py) plots the
same latencies against the pressure's achieved GB/s, which answers "how much
traffic did it take".  This figure divides by the eviction rate instead,
because that is the quantity the two owners must be compared AT: the device
generator and the host pool reach very different bandwidths, and a slope per
GB/s would compare two different amounts of SF work.  `sf_evict_per_s` is the
SF_EVICTION rate at CHA X (pass 4, `sfb_sf_state`), drawn in M/s (SI, 1e6/s).
The x offset does not matter -- a linear fit's slope is invariant under
shifting x -- so plotting the ABSOLUTE rate (ds §7.5) yields exactly the
Δ-over-Δ of ds §5.2.

PANELS.  One FILE per LS-home probe row, two stacked axes sharing x:

    row          whose L2 holds the line the probe reads            probe
    intraC       another core on the probe's own socket (home LS)   host cpu 36
    interD_nc    an S1 core, read by the CXL device with RdCurr     TGEN port 1
    interD_c     an S1 core, read by the CXL device with RdShared   TGEN port 1

The RS-home rows (interC, interCD_nc, interCD_c) get NO panel: ds §3.4 rule 2
prunes `victim_owner = dev` off them (the device is remote to a socket-0 CHA
and only lands on its RRQ, which is the `press_site = xsock` path control), so
those rows carry one owner and cannot show the comparison this figure IS.

LINES.  Per panel, `press_sf = alloc` and `press_site = home` only:

    colour  victim_owner   host  #2a78d6      dev  #4a3aa7   (figure A's, see
                                                            OWNER_COLOR)
    solid   cha_rel = same     the measurement, and the ONLY thing fitted
    dashed  cha_rel = diff     the control, thin and light
    marker  press_release = cleanevict   `alloc.dev(cleanevict)`, points only
    label   press_release = victim?      G14 could not witness the device
                                         evicting its own entry: its own line,
                                         its own fit, marked `G14?`

WHY `diff` IS A VERTICAL SPRAY AT x ~ 0, AND WHY THAT IS CORRECT.  `diff` puts
the identical pressure on CHA Y, so CHA X's SF_EVICTION rate stays at its idle
value and every `diff` rung lands on the same x.  It is drawn in rung order,
not x order, and it is not fitted: its message is "with no evictions at X, the
bystander's Δ p50 stays inside this spread", which is the width of the null.
`alloc.dev(cleanevict)` (ds §6 V3) lands there too, on purpose -- it is the
device insert path WITHOUT a victim, so it gives the intercept that
`alloc.dev(victim)` must be read against.

THE INTERVAL.  A slope from 4-6 rungs is worthless without one.  ds/plan ask
for a bootstrap resampled at the REP level: the run's unit of repetition is
the rep (3 of them per rung by default), so that is the unit whose variability
the interval must express.  That needs the per-rep values, which the frozen
summary does not carry today -- it is already reduced to one row per (line,
rung).  Two modes, and the figure always says which one it drew:

    --bootstrap rep   (default)  needs `p50_ns_reps` / `chaX_occ_per_ins_reps`
                                 in the summary: the per-rep co-run p50 and
                                 per-rep TOR occupancy, ';'-separated.  Each
                                 rung's reps are resampled with replacement,
                                 the rung-0 reps ONCE (so the anchor stays
                                 exactly 0), and the line is refitted.
    --bootstrap rung             resamples the RUNGS instead (a pairs
                                 bootstrap).  A different quantity: it
                                 expresses the fit's sensitivity to the ladder,
                                 not rep-to-rep noise.  Allowed, never silent
                                 -- the panel tag reads `95% CI (rung)`.

The repo rule this follows is plot_sfb._band()'s: an interval drawn from the
wrong quantity is worse than no interval, so nothing substitutes quietly.

THE FIGURE REFUSES RATHER THAN DRAWS AN EMPTY PANEL.  Every missing column,
missing owner, missing rung-0 anchor and too-short line is collected and
printed by name, and the script exits non-zero.  A panel with one owner on it
looks like a result ("the device costs nothing") and is not one.

WHAT IS WRITTEN ON A PANEL, AND WHY SO LITTLE.  Each plot box is 0.948 in
tall and a 6.5 pt line of legend text costs a tenth of it, so the panel says
only what cannot be said elsewhere: a SLOPE BOX with the two numbers (its
handles carry the colours, so it doubles as the owner key), and on the top
axis a one-and-a-half-line TAG with the row name, the slope's unit and the
interval's resampling unit.  Both are placed by MEASUREMENT, not by a fixed
corner (place_box): every line here leaves the origin and rises, so which
corner is empty depends on data that does not exist yet, and a box that has to
sit on a curve says so on stderr.  The rung-0 BASE and the meaning of the
dashed / diamond / hollow controls go to caption.md -- the base is printed by
this script's stdout for the caption to quote, and `--key` draws the control
vocabulary on the figure for a reviewer copy.

CANVAS: paperstyle.new_figure("full") = 3.335 in wide, two stacked axes,
FIG_H_IN_2 tall (derivation at the constant).  Include at 0.49\\textwidth in a
two-column figure*, the same way figure A's panels are included.

This script reads ONLY the frozen CSV under data/ (data/summary_sfb.csv,
schema 5 -- ds §7).  It never writes there.  `--demo` renders a SYNTHETIC,
watermarked layout preview into a --out outside this directory; its numbers
are invented and nothing it produces may be quoted.

Usage:
  python3 plot_sfb_slope.py                          # all three rows
  python3 plot_sfb_slope.py --row intraC             # one row
  python3 plot_sfb_slope.py --bootstrap rung         # ladder-resampled CI
  python3 plot_sfb_slope.py --key                    # + the control key
  python3 plot_sfb_slope.py --demo --out /tmp/x      # synthetic (watermarked)
"""

import argparse
import csv
import math
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.transforms import Bbox                             # noqa: E402
from matplotlib.ticker import MaxNLocator                          # noqa: E402

try:
    import numpy as np
except ImportError:                                                # pragma: no cover
    sys.exit("plot_sfb_slope: numpy is required (polyfit + bootstrap). "
             "pip3 install --user --break-system-packages numpy")

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
from paperstyle import (apply_paper_rc, new_figure, frame_axes,      # noqa: E402
                        fit_left_margin_multi, fit_bottom_margin,
                        ink_overflow, LEGEND_KW_TIGHT, FS_ANNOT, FS_LEGEND,
                        INK)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA_CSV = os.path.join(HERE, "data", "summary_sfb.csv")

# ---------------------------------------------------------------- vocabulary
# ds §3.4 rule 2: `victim_owner` has two values only on the LS-home rows.
ROWS_LS = ["intraC", "interD_nc", "interD_c"]
ROW_LABEL = {"intraC": "IntraC", "interD_nc": "InterD NC", "interD_c": "InterD C"}
ROWS_RS = ["interC", "interCD_nc", "interCD_c"]     # named only in error text

OWNERS = ["host", "dev"]                 # fixed order = the V2 comparison order
# THE SAME TWO COLOURS AS FIGURE A, and they must stay the same: a reader moves
# between the two figures and the colour is the only thing that carries the
# owner.  validate_palette.js (bundled dataviz skill, 2026-08-24, node 18)
# on "#2a78d6,#4a3aa7" --mode light --pairs all: ALL CHECKS PASS; the pair
# #4a3aa7<->#2a78d6 is deutan dE 13.0, tritan 17.4, normal 16.3, with the
# lightness band, chroma floor and contrast-vs-surface checks all PASS.
# The orange #eb6834 is NOT here: it belongs to `press_site = xsock`, which is
# a path control off this axis (ds §2, §3.4) and has its own appendix figure.
OWNER_COLOR = {"host": "#2a78d6", "dev": "#4a3aa7"}
# ds §2 `victim_owner`: WHO is applying the pressure, and under `alloc` also
# whose SF-X entry the victim takes -- `host` a core on the home socket (the
# back-invalidate is one mesh round trip to its L2), `dev` the CXL device on
# port 0 (the back-invalidate is one CXL link round trip to the DCOH).  Not a
# memory name: the line's home is fixed by the ROW, and this matrix never
# touches HDM (ds §9).  Word-for-word figure A's OWNER_LABEL.
OWNER_LABEL = {"host": "Host Core", "dev": "CXL Device"}
# The slope box states two numbers per panel and width is its whole budget, so
# it uses the one-word form of the same names.  The key spells them out.
OWNER_SHORT = {"host": "Host", "dev": "Device"}

REL_STYLE = {
    "diff": dict(ls=(0, (3, 1.5)), lw=0.7, alpha=0.70, marker="x"),
    "same": dict(ls="-",           lw=1.0, alpha=1.00, marker="o"),
}
REL_LABEL = {"diff": "Different CHA", "same": "Same CHA"}

# press_release (ds §2, §3.4) is part of the LINE KEY, exactly as in figure A:
# alloc.dev(victim) and alloc.dev(cleanevict) are two different lines at the
# same (row, owner, cha_rel), and `victim?` is a third -- the extractor writes
# it when G14 could not witness the device evicting its own entry, so the
# latency is a measurement but the victim_owner claim behind the colour is not.
# Keeping it out of the key would pool witnessed and unwitnessed cells into one
# regression, which is the one thing the mark exists to prevent.
RELEASES = ["victim", "victim?", "flush", "cleanevict", "pinfit",
            "pinfit?", ""]
UNWITNESSED = ("victim?", "pinfit?")
# ds §3.4/§6 V3 and ds §14.3: the two NO-VICTIM controls, drawn as points only.
# Both belong at x ~ 0 -- `cleanevict` because the DCOH gave the line up before
# the filter ever had to choose, `pinfit` because P + N_dev fitted inside the
# 25 ways and nothing had to go at all -- so neither is regressed and neither
# may be pooled with the victim line whose slope IS the result.
CTL_RELEASES = ("cleanevict", "pinfit")
CTL_RELEASE = "cleanevict"
CTL_MARKER = "D"
# The twin control gets its own mark rather than sharing the diamond: the two
# say different things (`cleanevict` = the DCOH released it, `pinfit` = nothing
# had to be released at all), and a reader who cannot tell them apart cannot
# read G16 off the figure.
PINFIT_MARKER = "s"

# ds §14.11 item 22: A POINT IS ONLY ON THE VICTIM LINE'S REGRESSION IF THE
# VICTIMS WERE THE DEVICE'S.  f_dev is the share that were, and the pin pool
# stops keeping up somewhere near the top of the ladder -- at which point the
# same x carries a MIXTURE of device and host victims and its y is a weighted
# average of two different costs.  Fitting those points would pull the slope
# toward the host's without saying so, so they are dropped from the fit and
# the panel's box says how many were used out of how many.  Points below the
# threshold are still DRAWN (they are measurements) and still labelled with
# their f_dev, so the reader can see the ladder run out.
F_DEV_MIN = 0.8

# THE PRESSURE THIS FIGURE FITS.  x is an eviction rate, so only a pressure
# that evicts can be regressed against it: `lookup` pressure hits an existing
# entry and allocates nothing (ds §2 `press_sf`), which puts its whole ladder
# on x ~ 0.  ds §5.2's two derived quantities are both Δ-over-Δ(SF_EVICTION),
# i.e. the `alloc` column.  `--sf lookup` is left reachable for inspection and
# will refuse on the x-spread guard, which is the honest answer.
DEFAULT_SF = "alloc"
# ds §2 `press_site`: `xsock` is a PATH control off the victim_owner axis, and
# it carries victim_owner = host -- drawn here it would put two different
# pressures on one colour.  It has its own appendix figure (sfb_rrq_ctl).
DEFAULT_SITE = "home"
# ds §7: the `quick` campaign is 3 rungs with no eviction-rate pass; it is the
# demo figure's input, never the paper's.
DEFAULT_CAMPAIGN = "normal"

# THE PRESSURE-POOL WIDTH (same rule and same value as plot_sfb.MAIN_NCPU).
# The alloc-knee sweep repeats one line at five `press_ncpu` values, which the
# extractor puts in the line key; keeping all five would draw one zig-zag
# through five pool widths.  A group that splits is narrowed to this width, and
# raises if this width is not among them.
MAIN_NCPU = "16"

# TOR_OCCUPANCY is counted in UNCORE cycles (src/experiments/home_interference/
# hi_sfb.h, and check_sfb.py gates on manifest `uncore_pinned`).  The probes pin
# MSR 0x620 = 0x1717 = 2.3 GHz, the same constant path2's extractors use --
# occupancy from an unpinned run is not convertible and check_sfb.py is what
# catches it, not this script.
UNCORE_GHZ = 2.3

G1_FLOOR = 0.80          # ds G1; hollow marker below it, exactly as figure A
MS = 2.6
MIN_FIT = 3              # a 2-point fit has zero residual: the CI would be a lie
MIN_DISTINCT_X = 3       # ... and needs the x's to actually differ
BOOT_N = 4000
BOOT_SEED = 20260824     # a paper figure must redraw byte-identical
REP_AGG_TOL = 0.05       # slope(per-rep medians) vs slope(summary column)

# TWO STACKED AXES ON ONE COLUMN-WIDE CANVAS.  The height is not a taste call:
# PLOT_STYLE §7 measures the set's plot box at 0.948 in tall, and both of these
# panels get exactly that, so a curve here has the same aspect as a curve in
# every other figure.  Budget: 2 x 0.948 box + 0.312 bottom furniture (tick row
# + x title, paid once, the axes share x) + 0.06 top pad + 0.07 between the
# boxes = 2.34 in.
FIG_H_IN_2 = 2.34
TOP_PAD_IN = 0.06        # a hair more than PLOT_STYLE's 0.04: the top y tick
                         # label is centred on the top spine and needs half its
                         # own height of air above it
HSPACE = 0.074           # fraction of the mean axes height ~= 0.07 in

# The two stacked quantities.  `scale` converts the CSV column into ns.
QUANTS = [
    ("p50", "Δ p50 (ns)", "Δ p50", 1.0),
    ("occ", "Δ TOR Occ (ns)", "Δ TOR Occ", 1.0 / UNCORE_GHZ),
]
X_LABEL = "SF Evictions (M/s)"

# A delta axis must show y = 0, and the rung-0 marker sits exactly on it, so
# leave display space below zero rather than hiding the anchor under the spine.
# The plotted values are untouched (same convention as plot_sfb.set_delta_ylim).
ZERO_GUTTER_FRAC = 0.05
# The same gutter on x, and for the same reason: `diff` and
# `alloc.dev(cleanevict)` sit at x ~ 0 BY CONSTRUCTION (no evictions at CHA X),
# so without it the whole control group is drawn on top of the left spine.  The
# axis still anchors at 0 and still carries the 0 tick; only display space is
# added, no value is shifted.
X_GUTTER_FRAC = 0.025
HEAD_ROOM_FRAC = 0.05    # air above the highest point.  Small on purpose:
                         # the boxes are sized in INCHES, so head room they do
                         # not need only widens the data range they cover

DEMO_WATERMARK = "SYNTHETIC LAYOUT PREVIEW - NOT DATA"

# ---------------------------------------------------------- schema contract
# ds §7 schema 5, as the extractor reduces it into data/summary_sfb.csv.
REQUIRED_COLS = ["row", "press_sf", "victim_owner", "press_site",
                 "press_release", "press_hint", "arena_lines", "arena_band_k",
                 "cha_rel", "same_set_k", "rung", "p50_ns", "sf_evict_per_s",
                 "chaX_occ_per_ins", "press_ncpu", "campaign_kind", "g1"]
# Only for --bootstrap rep: the per-rep values, ';'-separated, in rung order of
# the reps the extractor kept for that (line, rung).
REP_COLS = {"p50": "p50_ns_reps", "occ": "chaX_occ_per_ins_reps"}

# Columns that are NOT axes but still split a line if a campaign varied them
# (ds §7's grouping key carries every one of them).  A split is a refusal, not
# a silent overlay of two pressures on one colour.
SPLIT_COLS = ["press_hint", "arena_lines", "arena_band_k", "press_ncpu"]


class Refusal(Exception):
    """Everything wrong with the input, collected, so one run reports it all."""

    def __init__(self):
        super().__init__("")
        self.problems = []

    def add(self, what):
        self.problems.append(what)

    def raise_if_any(self):
        if self.problems:
            raise self


# ------------------------------------------------------------------- data
def fnum(s):
    """float or None -- an EMPTY cell means NOT MEASURED (ds §7), never 0."""
    s = (s or "").strip()
    if not s:
        return None
    try:
        return float(s)
    except ValueError:
        return None


def freps(s):
    """';'-separated per-rep values -> [float]; empty -> []."""
    return [float(v) for v in (s or "").split(";") if v.strip()]


def read_csv_rows(path, want_reps):
    """Raw dict rows plus the column check.  Refuses by NAME, not by count."""
    ref = Refusal()
    if not os.path.exists(path):
        ref.add("csv: %s does not exist" % path)
        ref.raise_if_any()
    with open(path, newline="") as fh:
        rd = csv.DictReader(fh)
        have = set(rd.fieldnames or [])
        raw = list(rd)
    miss = [c for c in REQUIRED_COLS if c not in have]
    if miss:
        ref.add("csv %s: missing schema-5 columns %s.\n"
                "    This looks like a schema-4 summary (v1 vocabulary).  ds §7 "
                "maps schema 4 into schema 5 IN THE EXTRACTOR, not here -- "
                "re-run extract_sfb.py so `press_owner` becomes `victim_owner` "
                "and the six v2 columns are appended, then point --csv at that "
                "summary." % (path, ", ".join(miss)))
    if want_reps:
        rmiss = [c for c in REP_COLS.values() if c not in have]
        if rmiss:
            ref.add("csv %s: missing the per-rep columns %s that "
                    "--bootstrap rep needs (';'-separated per-rep co-run p50 "
                    "and per-rep chaX_occ_per_ins for each (line, rung)).\n"
                    "    Either add them to extract_sfb.py's OUT_COLS, or pass "
                    "--bootstrap rung to resample the LADDER instead -- a "
                    "different quantity, which the panel tag then says."
                    % (path, ", ".join(rmiss)))
    ref.raise_if_any()
    return raw


def select(raw, *, row, sf, site, campaign):
    """The rows of one panel, already narrowed to this figure's slice."""
    out = []
    for r in raw:
        if r["row"] != row or r["press_sf"] != sf:
            continue
        if r["press_site"] != site or r["campaign_kind"] != campaign:
            continue
        if r["cha_rel"] not in REL_STYLE:          # same_set is not on this axis
            continue
        out.append(r)
    return out


def build_lines(sel, row, ref, want_reps):
    """Group a panel's rows into lines keyed (victim_owner, cha_rel, release).

    `press_release` is IN the key, figure A's rule: `victim`, `victim?` and
    `cleanevict` are three different pressures at the same coordinates and one
    regression may not pool them.
    """
    groups = {}
    for r in sel:
        rel = r["press_release"]
        if rel not in RELEASES:
            ref.add("%s: press_release %r is not one of %s"
                    % (row, rel, RELEASES))
            continue
        groups.setdefault((r["victim_owner"], r["cha_rel"], rel), []).append(r)

    lines = {}
    for key, rs in groups.items():
        for col in SPLIT_COLS:
            vals = {x[col] for x in rs}
            if len(vals) <= 1:
                continue
            if col == "press_ncpu" and MAIN_NCPU in vals:
                rs = [x for x in rs if x[col] == MAIN_NCPU]
                continue
            ref.add("%s %s: `%s` splits the line into %s -- one colour would "
                    "carry two pressures.  Narrow the summary (or the campaign) "
                    "to one value." % (row, "/".join(key), col, sorted(vals)))
        pts = []
        for r in rs:
            pts.append(dict(
                rung=int(r["rung"]),
                x=(fnum(r["sf_evict_per_s"]) or 0.0) / 1e6
                if fnum(r["sf_evict_per_s"]) is not None else None,
                p50=fnum(r["p50_ns"]),
                occ=fnum(r["chaX_occ_per_ins"]),
                g1=fnum(r["g1"]),
                # schema 6 only (ds §14.2); None on every schema-5 line, and
                # None means "not measured", which the fit filter treats as
                # "do not exclude" -- a v2 line has no pin pool to fall behind.
                f_dev=fnum(r.get("f_dev", "")),
                reps={q: (freps(r.get(REP_COLS[q], "")) if want_reps else [])
                      for q, _, _, _ in QUANTS},
            ))
        pts.sort(key=lambda p: p["rung"])
        lines[key] = dict(pts=pts, doubted=(key[2] in UNWITNESSED))
    return lines


def check_panel(lines, row, ref, want_reps):
    """Everything this panel needs, named one by one when it is not there."""
    for owner in OWNERS:
        if not any(k[0] == owner and k[1] == "same"
                   and k[2] not in CTL_RELEASES for k in lines):
            ref.add("%s: no `victim_owner = %s` x `cha_rel = same` line.  The "
                    "figure compares the two owners' slopes (ds §6 V2); with "
                    "one of them absent the panel would show a single line and "
                    "read as 'the other owner costs nothing'." % (row, owner))
    for key, ln in lines.items():
        name = "%s %s" % (row, "/".join(key))
        pts = ln["pts"]
        p0 = next((p for p in pts if p["rung"] == 0), None)
        if p0 is None:
            ref.add("%s: no rung-0 anchor -- every y on this figure is a delta "
                    "from it" % name)
            continue
        for q, _, qshort, _ in QUANTS:
            if p0[q] is None:
                ref.add("%s: rung-0 %s is empty, so the %s axis has no baseline"
                        % (name, "p50_ns" if q == "p50" else "chaX_occ_per_ins",
                           qshort))
        if key[1] != "same" or key[2] in CTL_RELEASES:
            continue                     # only the fitted lines carry the rest
        for q, _, qshort, _ in QUANTS:
            usable = [p for p in pts if p["x"] is not None and p[q] is not None]
            if len(usable) < MIN_FIT:
                ref.add("%s: only %d rung(s) carry BOTH sf_evict_per_s and %s "
                        "-- a fit needs %d (pass 4 `sfb_sf_state` is what fills "
                        "the eviction rate; it does not run on every rung)"
                        % (name, len(usable), qshort, MIN_FIT))
                continue
            if len({round(p["x"], 9) for p in usable}) < MIN_DISTINCT_X:
                ref.add("%s: the %s fit has < %d distinct eviction rates -- the "
                        "x axis has no spread to regress against"
                        % (name, qshort, MIN_DISTINCT_X))
            # `p0` is checked TOO, and it is not in `usable`: rung 0 carries the
            # baseline every delta on this line is measured against, so _rep_y()
            # resamples its reps even when its own x is empty and it never
            # enters the fit.  Without it np.median([]) turns the whole slope
            # into a silent nan, the panel prints `n/a` beside a rising curve
            # and the script still exits 0 -- the one outcome this figure's
            # refusal contract exists to prevent.
            if want_reps and any(len(p["reps"][q]) < 2 for p in usable + [p0]):
                ref.add("%s: %s has a rung with fewer than 2 per-rep values, so "
                        "a rep-level resample is degenerate there"
                        % (name, qshort))


# -------------------------------------------------------------- the fit
def _fit(xs, ys):
    """Least-squares slope, ds §5.2's Δ-over-Δ.  numpy.polyfit, degree 1."""
    return float(np.polyfit(np.asarray(xs), np.asarray(ys), 1)[0])


def _median(v):
    return float(np.median(np.asarray(v)))


def series(pts, quant, scale, f_dev_min=None):
    """(xs, ys) of the points that carry both coordinates, x-sorted.

    @f_dev_min drops the points whose SF victims were not mostly the DEVICE's
    (ds §14.11 item 22).  A point with no f_dev at all is KEPT: that is a
    schema-5 line, which has no pin pool and so nothing that can fall behind.
    """
    use = [p for p in pts if p["x"] is not None and p[quant] is not None]
    if f_dev_min is not None:
        use = [p for p in use
               if p.get("f_dev") is None or p["f_dev"] >= f_dev_min
               or p["rung"] == 0]
    use.sort(key=lambda p: p["x"])
    p0 = next(p for p in pts if p["rung"] == 0)
    return use, [p["x"] for p in use], [(p[quant] - p0[quant]) * scale for p in use]


def _rep_y(use, pts, quant, scale, rng=None):
    """y of each used rung from the PER-REP values, anchored on rung 0.

    The anchor is one draw, reused for rung 0's own value and as every other
    rung's baseline, so rung 0 stays exactly 0 while the baseline's own noise
    still tilts the line -- which is the honest thing: every delta on this
    figure is measured against that one rung-0 run.
    `rng = None` returns the point estimate (no resampling).
    """
    p0 = next(p for p in pts if p["rung"] == 0)
    def draw(v):
        return _median(rng.choice(v, size=len(v), replace=True)) if rng else _median(v)
    base = draw(p0["reps"][quant])
    return [0.0 if p["rung"] == 0 else (draw(p["reps"][quant]) - base) * scale
            for p in use]


def slope_ci(pts, quant, scale, mode, rng, n_boot, name=None,
             f_dev_min=None):
    """(slope, lo, hi, n_used, n_all) -- the fit and its 95 % bootstrap interval.

    `rep`  resamples the REPS inside each rung, which is the run's unit of
           repetition.  THE POINT ESTIMATE IS FITTED ON THE SAME ESTIMATOR the
           bootstrap resamples (the per-rep medians), not on the summary's own
           reduction of them -- otherwise the quoted slope and its interval are
           two different quantities and the slope can land outside its own
           interval.  Where the two disagree by more than REP_AGG_TOL the
           summary and its per-rep column are inconsistent, and that is said
           out loud rather than papered over.
    `rung` resamples the LADDER's points with replacement -- the fit's
           sensitivity to which rungs were run, not rep-to-rep noise.
    """
    use, xs, ys = series(pts, quant, scale, f_dev_min)
    n_all = len(series(pts, quant, scale)[0])
    boots = []
    if mode == "rep":
        slope = _fit(xs, _rep_y(use, pts, quant, scale))
        agg = _fit(xs, ys)
        if name and abs(slope - agg) > REP_AGG_TOL * max(abs(agg), 1e-9):
            print("  WARNING %s: slope from the per-rep medians (%.4g) and from "
                  "the summary's reduced column (%.4g) differ by more than %.0f%% "
                  "-- the two columns describe different reductions"
                  % (name, slope, agg, 100 * REP_AGG_TOL), file=sys.stderr)
        for _ in range(n_boot):
            boots.append(_fit(xs, _rep_y(use, pts, quant, scale, rng)))
    else:
        slope = _fit(xs, ys)
        idx = np.arange(len(xs))
        xa, ya = np.asarray(xs), np.asarray(ys)
        for _ in range(n_boot):
            for _try in range(8):
                take = rng.choice(idx, size=len(idx), replace=True)
                if len(set(np.round(xa[take], 9))) >= 2:
                    break
            else:
                continue
            boots.append(_fit(xa[take], ya[take]))
    lo, hi = (float("nan"), float("nan"))
    if boots:
        lo, hi = (float(v) for v in np.percentile(boots, [2.5, 97.5]))
    return slope, lo, hi, len(use), n_all


def slope_text(owner, slope, lo, hi, doubted, n_used=None, n_all=None):
    """`Host 4.1 [2.0, 6.3]` -- the unit lives once, in the legend title.

    `n/N` is appended only when the f_dev filter actually dropped a point (ds
    §14.11 item 22).  Silence means every point of the ladder was fitted, which
    is the ordinary case and does not need the width.
    """
    def g(v):
        if v is None or (isinstance(v, float) and math.isnan(v)):
            return "n/a"
        return ("%.3g" % v) if abs(v) < 1000 else ("%.0f" % v)
    used = ""
    if n_used is not None and n_all is not None and n_used != n_all:
        used = " %d/%d" % (n_used, n_all)
    return "%s %s [%s, %s]%s%s" % (OWNER_SHORT[owner], g(slope), g(lo), g(hi),
                                   used, " G14?" if doubted else "")


# ------------------------------------------------------------------ drawing
def trim_ticks(ax):
    """Drop the ticks the locator placed OUTSIDE the limits, both axes.

    MaxNLocator returns a lattice that usually overhangs the view, and
    matplotlib keeps those extra Tick objects alive with their labels parked
    just past the spine.  They are not drawn, but they are real Text in the
    figure, so paperstyle.ink_overflow() reports them as ink off the canvas and
    a genuine clipped label is then lost in the noise.  Freezing the in-range
    subset as a FixedLocator removes them, and the box keeps exactly the ticks
    it shows.  Call it AFTER the limits are final.
    """
    for axis, (lo, hi) in ((ax.xaxis, ax.get_xlim()), (ax.yaxis, ax.get_ylim())):
        keep = [t for t in axis.get_majorticklocs() if lo <= t <= hi]
        axis.set_ticks(keep)


# Where a box may go, in order of preference.  "Preference" is the reading
# order of the panel: the result box wants the corner a reader lands on after
# the curves, and the key wants the one furthest from them.
BOX_LOCS = ["lower right", "upper left", "lower left", "upper right",
            "center right", "center left", "lower center", "upper center"]
# How much clear air a box must have around it.  The rule was set as "~6 pt"
# on the 6.6 in DESIGN canvas, which LaTeX shrinks by half; this figure is
# drawn at print size, so the same printed gap is 3 pt here.
BOX_DAYLIGHT_PT = 3.0
OCCUPIED = 1000          # the score a corner another box already holds


def _segments_px(ax):
    """Every drawn data segment of `ax` as display-space point pairs."""
    segs = []
    for ln in ax.lines:
        xy = ln.get_xydata()
        if len(xy) == 0:
            continue
        pts = ax.transData.transform(xy)
        if len(pts) == 1:
            segs.append((pts[0], pts[0]))
            continue
        segs += list(zip(pts[:-1], pts[1:]))
    return segs


def _hits(box, segs, samples=24):
    """How many sampled points of `segs` fall inside `box` (display space).

    Sampling the SEGMENTS, not the vertices: a legend can sit clear of every
    marker and still have a line running through it, which is the failure the
    "measured daylight" rule exists to catch.
    """
    n = 0
    for a, b in segs:
        for i in range(samples + 1):
            t = i / samples
            x, y = a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1])
            if box.x0 <= x <= box.x1 and box.y0 <= y <= box.y1:
                n += 1
                break
    return n


def place_box(ax, handles, title, *, ncol=1, avoid=(), name=""):
    """Put a legend in the first BOX_LOCS corner that has real daylight.

    A fixed corner is what the rest of the set does, but this figure's corners
    depend on data that does not exist yet: the lines all leave the origin and
    rise, and how steeply decides which corner is empty.  So the corner is
    MEASURED -- built, drawn, inflated by BOX_DAYLIGHT_PT and tested against
    the interpolated segments (and against the boxes already placed) -- and the
    first clear one wins.  If none is clear the least-bad one is kept and said
    out loud, because a box sitting on a curve is a defect a reader cannot
    undo.
    """
    segs = _segments_px(ax)
    fig = ax.figure
    inflate = BOX_DAYLIGHT_PT * fig.dpi / 72.0
    best = None
    for loc in BOX_LOCS:
        leg = ax.legend(handles=handles, loc=loc, ncol=ncol, title=title,
                        **dict(LEGEND_KW_TIGHT, handlelength=1.4))
        leg.get_title().set_fontsize(FS_LEGEND)
        leg.get_title().set_color(INK)
        leg._legend_box.align = "left"
        leg.set_zorder(10)
        fig.canvas.draw()
        bb = leg.get_window_extent(fig.canvas.get_renderer()).expanded(1, 1)
        bb = Bbox.from_extents(bb.x0 - inflate, bb.y0 - inflate,
                               bb.x1 + inflate, bb.y1 + inflate)
        # A box ON TOP OF ANOTHER BOX is the one outcome worse than a box on
        # a curve -- the reader loses a whole label, not part of a line -- so
        # an occupied corner is weighted out of contention rather than scored.
        n = _hits(bb, segs) + OCCUPIED * sum(1 for o in avoid if bb.overlaps(o))
        if n == 0:
            return leg, leg.get_window_extent(fig.canvas.get_renderer())
        if best is None or n < best[0]:
            best = (n, loc)
        leg.remove()
    n, loc = best
    print("  WARNING %s: no corner has %g pt of daylight; using %r, where %d "
          "drawn segment(s) or already-placed box(es) reach into it"
          % (name or ax.get_ylabel(), BOX_DAYLIGHT_PT, loc, n), file=sys.stderr)
    leg = ax.legend(handles=handles, loc=loc, ncol=ncol, title=title,
                    **dict(LEGEND_KW_TIGHT, handlelength=1.4))
    leg.get_title().set_fontsize(FS_LEGEND)
    leg.get_title().set_color(INK)
    leg._legend_box.align = "left"
    leg.set_zorder(10)
    fig.canvas.draw()
    return leg, leg.get_window_extent(fig.canvas.get_renderer())


def delta_ylim(ax, vals):
    """0-anchored limits: a gutter below zero, a little air above the top point."""
    lo, hi = min(list(vals) + [0.0]), max(list(vals) + [0.0])
    span = (hi - lo) or 1.0
    hi += HEAD_ROOM_FRAC * span
    lo -= ZERO_GUTTER_FRAC * span
    ax.set_ylim(lo, hi)


def draw_quant(lines, row, quant, qlabel, qshort, scale, *, ax, mode, rng,
               n_boot, demo, key, first, ylim=None):
    entries, ys_all, xs_all, diag = [], [], [], []
    for owner in OWNERS:
        # `diff` first, so the control is drawn UNDER the measurement it exists
        # to be read against.
        for rel in ("diff", "same"):
            for release in [r for r in RELEASES if (owner, rel, r) in lines]:
                ln = lines[(owner, rel, release)]
                pts = ln["pts"]
                p0 = next(p for p in pts if p["rung"] == 0)
                use, xs, ys = series(pts, quant, scale)
                if not use:
                    continue
                col = OWNER_COLOR[owner]
                xs_all += xs
                ys_all += ys
                if release in CTL_RELEASES:
                    # ds §6 V3 and ds §14.3: BOTH no-victim controls are a
                    # CLUSTER at x ~ 0 -- `cleanevict` because the DCOH gave
                    # the line up before the filter had to choose, `pinfit`
                    # because everything fitted in the 25 ways -- so a line
                    # through either would draw a slope it does not have.
                    for p, x, y in zip(use, xs, ys):
                        ok = (p["g1"] is None) or (p["g1"] >= G1_FLOOR)
                        ax.plot([x], [y], marker=CTL_MARKER, ms=MS, mew=0.6,
                                mec=col, mfc=(col if ok else "white"),
                                ls="none", zorder=5)
                    continue
                st = REL_STYLE[rel]
                if rel == "diff":
                    # x is pinned at the idle rate here, so rung order is the
                    # only order that carries information (see the header).
                    ordr = sorted(use, key=lambda p: p["rung"])
                    ox = [p["x"] for p in ordr]
                    oy = [(p[quant] - p0[quant]) * scale for p in ordr]
                else:
                    ox, oy = xs, ys
                ax.plot(ox, oy, color=col, ls=st["ls"], lw=st["lw"],
                        alpha=st["alpha"], zorder=4, solid_capstyle="round")
                for p, x, y in zip(use, xs, ys):
                    ok = (p["g1"] is None) or (p["g1"] >= G1_FLOOR)
                    ax.plot([x], [y], marker=st["marker"], ms=MS, mew=0.6,
                            mec=col, mfc=(col if ok else "white"), ls="none",
                            alpha=st["alpha"], zorder=5)
                    # ds §14.5: the victim line's points carry f_dev, because
                    # the slope means "per DEVICE victim" only where f_dev is
                    # near 1.  A point the fit dropped says so in the same
                    # place it says its value, so the reader never has to
                    # infer which points the number came from.
                    if p.get("f_dev") is not None and rel == "same":
                        ax.annotate("%.2f" % p["f_dev"], (x, y),
                                    textcoords="offset points", xytext=(0, 4),
                                    #: 2026-09-08: was FS_ANNOT - 1.0 = 5.5,
                                    #: under PLOT_STYLE.md s2's 6.0 pt floor.
                                    #: An in-plot value label takes the
                                    #: annotation size, not less.
                                    ha="center", fontsize=FS_ANNOT,
                                    color=col,
                                    alpha=1.0 if p["f_dev"] >= F_DEV_MIN else 0.55,
                                    zorder=6)
                if rel != "same":
                    continue
                sl, lo, hi, n, n_all = slope_ci(
                    pts, quant, scale, mode, rng, n_boot,
                    name="%s %s/%s" % (row, "/".join(
                        (owner, rel, release)), quant),
                    f_dev_min=F_DEV_MIN)
                entries.append(Line2D([], [], color=col, lw=1.0, marker="o",
                                      ms=MS, mfc=col,
                                      label=slope_text(owner, sl, lo, hi,
                                                       ln["doubted"],
                                                       n, n_all)))
                diag.append((row, quant, owner, sl, lo, hi, n, len(pts),
                             (p0[quant] * scale) if p0[quant] is not None
                             else float("nan")))

    xmax = (max(xs_all) * 1.04) if xs_all else 1.0
    ax.set_xlim(-X_GUTTER_FRAC * xmax, xmax)
    if ylim is not None:
        ax.set_ylim(*ylim)
    else:
        delta_ylim(ax, ys_all)
    ax.set_ylabel(qlabel)
    ax.xaxis.set_major_locator(MaxNLocator(nbins=5))
    ax.yaxis.set_major_locator(MaxNLocator(nbins=4))
    trim_ticks(ax)
    if demo:
        ax.text(0.5, 0.5, DEMO_WATERMARK, transform=ax.transAxes,
                fontsize=FS_ANNOT, color="#d03b3b", ha="center", va="center",
                rotation=10, alpha=0.8, zorder=7)
    frame_axes(ax)

    # THE SLOPE BOX is this figure's result, so it is a legend whose ENTRIES
    # are the numbers: the handle carries the colour, so one object both states
    # the slope and says which line it belongs to.
    #
    # EVERY LINE OF TEXT IN A BOX IS A LINE OF CURVE IT COVERS.  The plot box
    # is 0.948 in tall and a 6.5 pt legend line costs ~0.09 in of it, so the
    # slope box carries the two numbers and nothing that is written elsewhere:
    # the y axis title already names the quantity, and the rung-0 BASE -- which
    # figure A's tag prints for these same rows -- goes to caption.md, fed by
    # this script's stdout.
    #
    # TWO SMALL BOXES BEAT ONE TALL ONE, which is why the row name and the
    # units are a separate TAG instead of the slope box's title: placed on its
    # own it can take a corner the combined three-line box would not fit in,
    # and the panel loses two thin strips of curve instead of one thick one.
    # Order is importance: the slopes pick their corner first, the tag works
    # around them, the optional key last.
    boxes = [(entries, None, 1, "%s %s slopes" % (row, qshort))]
    if first:                     # the tag belongs to the FILE, not to the axis
        boxes.append(([], "%s\nns/(M/s) · 95%% CI (%s)" % (ROW_LABEL[row], mode),
                      1, "%s tag" % row))
    if key:
        boxes.append((key, None, 2, "%s key" % row))
    placed, prev = [], None
    for handles, title, ncol, nm in boxes:
        if prev is not None:
            # ax.legend() REPLACES the axes' legend, so each box has to be
            # promoted to a plain artist before the next one is built.
            ax.add_artist(prev)
        prev, bb = place_box(ax, handles, title, ncol=ncol, avoid=placed,
                             name=nm)
        placed.append(bb)
    return diag


def style_key(lines):
    """The control vocabulary -- `--key` only, and then on ONE axis of ONE file.

    Off by default: the slope box's handles already decode the two colours,
    and what is left (dashed = the different-CHA control, diamond = the
    cleanevict control, hollow = G1 failed) is the x ~ 0 cluster, which
    caption.md names.  A six-entry box costs a third of a 0.948 in plot box,
    which is more of the curve than those three channels are worth on the
    paper copy; on a reviewer copy `--key` buys it back.

    Where it is drawn: the first row's top axis.  The three row files are the
    three panels of one figure* and colour and style mean the same thing in
    all of them, so a key on each would spend the same canvas three times
    (figure A puts its key on one panel of twelve for the same reason).

    Built from the lines on that panel, except the G1 entry, which documents
    the convention whether or not this campaign tripped it (as figure A does).
    """
    hs = [Line2D([], [], color=OWNER_COLOR[o], lw=1.0, label=OWNER_LABEL[o])
          for o in OWNERS if any(k[0] == o for k in lines)]
    for rel in ("same", "diff"):
        if not any(k[1] == rel and k[2] not in CTL_RELEASES for k in lines):
            continue
        st = REL_STYLE[rel]
        hs.append(Line2D([], [], color=INK, ls=st["ls"], lw=st["lw"],
                         marker=st["marker"], ms=MS, mfc=INK,
                         label=REL_LABEL[rel]))
    if any(k[2] == "cleanevict" for k in lines):
        hs.append(Line2D([], [], color=INK, ls="none", marker=CTL_MARKER,
                         ms=MS, mfc=INK, label="CleanEvict Ctl"))
    if any(k[2] in ("pinfit", "pinfit?") for k in lines):
        hs.append(Line2D([], [], color=INK, ls="none", marker=PINFIT_MARKER,
                         ms=MS, mfc="none", mew=0.8, label="PinFit Ctl"))
    hs.append(Line2D([], [], color=INK, ls="none", marker="o", ms=MS,
                     mfc="white", mew=0.6, label="G1 Failed"))
    return hs


def draw_row_figure(lines, row, *, out_dir, mode, rng, n_boot, demo, ylims,
                    with_key):
    fig, axes = new_figure("full", height=FIG_H_IN_2, nrows=2, sharex=True)
    fig.subplots_adjust(top=1 - TOP_PAD_IN / fig.get_figheight(), right=0.985,
                        hspace=HSPACE)
    key = style_key(lines) if with_key else None
    diag = []
    for i, (quant, qlabel, qshort, scale) in enumerate(QUANTS):
        diag += draw_quant(lines, row, quant, qlabel, qshort, scale,
                           ax=axes[i], mode=mode, rng=rng, n_boot=n_boot,
                           demo=demo, key=(key if i == 0 else None),
                           first=(i == 0), ylim=ylims.get(quant))
    axes[1].set_xlabel(X_LABEL)
    fit_left_margin_multi(fig, list(axes))
    fit_bottom_margin(fig, axes[1])

    over = ink_overflow(fig)
    if over:
        print("  WARNING %s: text off canvas: %s" % (row, over), file=sys.stderr)

    stem = "sfb_victim_slope_%s" % row
    os.makedirs(out_dir, exist_ok=True)
    fig.savefig(os.path.join(out_dir, stem + ".pdf"))
    fig.savefig(os.path.join(out_dir, stem + ".png"), dpi=300)
    plt.close(fig)
    return stem, diag


# ------------------------------------------------------------------- demo
def synth_raw():
    """Synthetic schema-5 ROWS for the LAYOUT preview only.

    Invented shapes: a host slope, a steeper device slope, flat `diff`
    controls, a cleanevict cluster at x ~ 0.  They go through the same
    validation and fitting path as real rows on purpose -- the preview is only
    worth having if it exercises the code that draws the paper figure.
    Nothing here is a prediction and nothing here may be quoted.
    """
    import random
    rnd = random.Random(11)
    # PLACEHOLDER ANCHORS, not readings.  They only put each panel at a
    # plausible height; they are NOT read from data/ and none of them may be
    # quoted as a row's rung-0 base (a real run prints that on stdout, and two
    # of these three are nowhere in the frozen summary).
    base = {"intraC": (66.7, 145.9), "interD_nc": (592.0, 40.2),
            "interD_c": (613.0, 44.8)}
    out = []
    for row in ROWS_LS:
        b50, bocc = base[row]
        for owner in OWNERS:
            for rel in ("same", "diff"):
                rates = [0.00002, 8.0, 16.9, 27.4, 34.1, 42.1] if owner == "host" \
                    else [0.00002, 4.1, 9.3, 14.2, 18.6]
                for i, mrate in enumerate(rates):
                    xr = mrate if rel == "same" else 0.00002
                    k50 = (1.9 if owner == "host" else 4.6)
                    kocc = (2.6 if owner == "host" else 7.1)
                    d50 = (k50 * mrate if rel == "same" else 0.0) + rnd.gauss(0, 1.1)
                    docc = ((kocc * mrate if rel == "same" else 0.0)
                            + rnd.gauss(0, 1.4)) * UNCORE_GHZ
                    reps50 = [b50 + d50 + rnd.gauss(0, 2.2) for _ in range(3)]
                    repsoc = [bocc + docc + rnd.gauss(0, 3.0) for _ in range(3)]
                    if i == 0:
                        d50, docc = 0.0, 0.0
                        reps50 = [b50 + rnd.gauss(0, 2.2) for _ in range(3)]
                        repsoc = [bocc + rnd.gauss(0, 3.0) for _ in range(3)]
                    out.append(dict(
                        row=row, press_sf="alloc", victim_owner=owner,
                        press_site="home", press_release="victim",
                        press_hint=("RdOwn" if owner == "dev" else ""),
                        arena_lines=("2048" if owner == "dev" else ""),
                        arena_band_k=("32" if owner == "dev" else ""),
                        cha_rel=rel, same_set_k="", rung=str(i),
                        p50_ns="%.2f" % (b50 + d50),
                        sf_evict_per_s="%.6g" % (xr * 1e6),
                        chaX_occ_per_ins="%.3f" % (bocc + docc),
                        press_ncpu=(MAIN_NCPU if owner == "host" else "0"),
                        campaign_kind="normal", g1="%.3f" % (0.99 - 0.25 * (i == 5)),
                        p50_ns_reps=";".join("%.3f" % v for v in reps50),
                        chaX_occ_per_ins_reps=";".join("%.3f" % v for v in repsoc)))
            if owner != "dev":
                continue
            for rel in ("same", "diff"):
                for i in range(3):
                    d50 = 5.0 + 3.0 * i + rnd.gauss(0, 1.0)
                    docc = (9.0 + 6.0 * i) * UNCORE_GHZ
                    if i == 0:
                        d50, docc = 0.0, 0.0
                    out.append(dict(
                        row=row, press_sf="alloc", victim_owner="dev",
                        press_site="home", press_release="cleanevict",
                        press_hint="RdShared", arena_lines="8192",
                        arena_band_k="0", cha_rel=rel, same_set_k="",
                        rung=str(i), p50_ns="%.2f" % (b50 + d50),
                        sf_evict_per_s="%.6g" % (2.0e4 * i),
                        chaX_occ_per_ins="%.3f" % (bocc + docc),
                        press_ncpu="0", campaign_kind="normal", g1="0.985",
                        p50_ns_reps=";".join("%.3f" % (b50 + d50) for _ in range(3)),
                        chaX_occ_per_ins_reps=";".join("%.3f" % (bocc + docc)
                                                       for _ in range(3))))
    return out


# ------------------------------------------------------------------- main
def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", default=DATA_CSV, help="frozen summary (schema 5)")
    ap.add_argument("--row", choices=ROWS_LS, help="one probe row instead of all three")
    ap.add_argument("--out", help="output directory (default: this figure dir; "
                                  "REQUIRED, and outside it, with --demo)")
    ap.add_argument("--sf", choices=["alloc", "lookup"], default=DEFAULT_SF)
    ap.add_argument("--press-site", choices=["home", "xsock"], default=DEFAULT_SITE)
    ap.add_argument("--campaign", default=DEFAULT_CAMPAIGN)
    ap.add_argument("--bootstrap", choices=["rep", "rung"], default="rep",
                    help="resampling unit of the 95%% interval (rep = the run's "
                         "unit of repetition, needs the per-rep columns)")
    ap.add_argument("--boot-n", type=int, default=BOOT_N)
    ap.add_argument("--seed", type=int, default=BOOT_SEED)
    ap.add_argument("--per-row-y", action="store_true",
                    help="give each row its own y range (default: one range "
                         "across the three rows, so a slope looks the same "
                         "steepness wherever it is read)")
    ap.add_argument("--key", action="store_true",
                    help="draw the style key on the first row's top axis.  Off "
                         "by default: the slope box's own handles already "
                         "decode the two colours, and the three channels left "
                         "(dashed = different CHA, diamond = the cleanevict "
                         "control, hollow = G1 failed) all sit in the x ~ 0 "
                         "cluster and are named in caption.md -- a 6-entry box "
                         "costs a third of a 0.948 in plot box")
    ap.add_argument("--demo", action="store_true",
                    help="synthetic, watermarked layout preview")
    a = ap.parse_args(argv)

    if a.demo:
        if not a.out or os.path.abspath(a.out).startswith(HERE):
            sys.exit("--demo needs --out OUTSIDE the figure directory")
        raw = synth_raw()
    else:
        try:
            raw = read_csv_rows(a.csv, a.bootstrap == "rep")
        except Refusal as ref:
            for p in ref.problems:
                print("plot_sfb_slope: " + p, file=sys.stderr)
            return 1
    out_dir = a.out or HERE
    rows = [a.row] if a.row else ROWS_LS

    ref = Refusal()
    panels = {}
    for row in rows:
        sel = select(raw, row=row, sf=a.sf, site=a.press_site,
                     campaign=a.campaign)
        if not sel:
            ref.add("%s: no rows with press_sf=%s, press_site=%s, "
                    "campaign_kind=%s.  %s" % (
                        row, a.sf, a.press_site, a.campaign,
                        "The RS-home rows (%s) are pruned by ds §3.4 rule 2 and "
                        "have no panel." % ", ".join(ROWS_RS)))
            continue
        lines = build_lines(sel, row, ref, a.bootstrap == "rep")
        check_panel(lines, row, ref, a.bootstrap == "rep")
        panels[row] = lines
    if ref.problems:
        print("plot_sfb_slope: refusing to draw -- %d problem(s):"
              % len(ref.problems), file=sys.stderr)
        for p in ref.problems:
            print("  - " + p, file=sys.stderr)
        print("  (an empty or half-drawn panel reads as a result; none is "
              "written)", file=sys.stderr)
        return 1

    apply_paper_rc()
    rng = np.random.default_rng(a.seed)

    # ONE y RANGE ACROSS THE THREE ROWS per quantity (unless --per-row-y): the
    # three panels sit side by side in one figure*, and a per-panel range would
    # make a shallow slope look as steep as a large one.
    ylims = {}
    if not a.per_row_y and len(panels) > 1:
        for quant, _, _, scale in QUANTS:
            vals = []
            for lines in panels.values():
                for ln in lines.values():
                    vals += series(ln["pts"], quant, scale)[2]
            if vals:
                lo, hi = min(vals + [0.0]), max(vals + [0.0])
                span = (hi - lo) or 1.0
                ylims[quant] = (lo - ZERO_GUTTER_FRAC * span,
                                hi + HEAD_ROOM_FRAC * span)

    made, diag = [], []
    for row in rows:
        stem, d = draw_row_figure(panels[row], row, out_dir=out_dir,
                                  mode=a.bootstrap, rng=rng, n_boot=a.boot_n,
                                  demo=a.demo, ylims=ylims,
                                  with_key=(a.key and row == rows[0]))
        made.append(stem)
        diag += d

    # The numbers caption.md and writing.tex quote, including the rung-0 base
    # the panel no longer prints.
    print("%-11s %-4s %-5s %10s %10s %10s %9s  %s"
          % ("row", "y", "owner", "slope", "ci_lo", "ci_hi", "base_ns",
             "pts_used/rungs"))
    for row, quant, owner, sl, lo, hi, n, tot, base in diag:
        print("%-11s %-4s %-5s %10.4g %10.4g %10.4g %9.1f  %d/%d"
              % (row, quant, owner, sl, lo, hi, base, n, tot))
    print("\n".join(made))
    return 0


if __name__ == "__main__":
    sys.exit(main())
