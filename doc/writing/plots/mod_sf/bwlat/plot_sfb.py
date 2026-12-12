#!/usr/bin/env python3
"""
plot_sfb -- the ldir_sf_busy figure set: does an LDir-resolved read (a line
held M in another core's L2, answered by a cache-to-cache forward) queue when
the pressure is concentrated on its own CHA, and then on its own SF sets?

Design doc: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
Results:    doc/opened_issues/ldir_sf_busy/README.md
Data:       data/summary_sfb.csv (frozen, one line per (line, rung)).

Renders (x = pressure bandwidth, y = the probe's added p50 latency):
  sfb_4_figs/sfb_path{1,3}_{lookup,alloc}.pdf   THE PAPER PANELS (--path-panels)
  sfb_preview        the merged 2x2 (pairs of probe rows x lookup/alloc)
  sfb_preview_full   the 12-panel contact sheet; sub_fig/ one PDF per panel
  sfb_4_figs/sfb_{host,dev}_{lookup,alloc}.pdf  (--pair-panels)
  tor_witness_preview/  one probe row per figure, TOR residency on a right axis
  plus the K sweep (--k-sweep), the xsock path control (--rrq-ctl), the
  mixture row (--mixture) and a synthetic layout preview (--demo).

Usage:
  python3 plot_sfb.py --path-panels both    # the paper panels (+ witness preview)
  python3 plot_sfb.py --preview             # the merged 2x2 + the 12 panels
  python3 plot_sfb.py                       # all 12 panels, no bars
  python3 plot_sfb.py --iqr                 # all 12 panels, p25/p75 I-bars
  python3 plot_sfb.py --row intraC --sf lookup # one panel
  python3 plot_sfb.py --rrq-ctl             # the xsock path control, appendix
  python3 plot_sfb.py --campaign quick      # the shakedown run, demo_ prefix
  python3 plot_sfb.py --demo --out /tmp/x   # synthetic previews (watermarked) [C1]
"""

import argparse
import contextlib
import csv
import math
import os
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt                                    # noqa: E402
from matplotlib.legend_handler import HandlerTuple                 # noqa: E402
from matplotlib.lines import Line2D                                # noqa: E402
from matplotlib.ticker import MaxNLocator                          # noqa: E402
from matplotlib.transforms import Bbox                             # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))))
import paperstyle as ps                                            # noqa: E402
from paperstyle import (apply_paper_rc, apply_design_rc,             # noqa: E402
                        new_figure, frame_axes,
                        fit_left_margin, fit_bottom_margin,
                        LEGEND_KW_TIGHT, FS_AXIS, FS_ANNOT, INK)

HERE = os.path.dirname(os.path.abspath(__file__))
DATA_CSV = os.path.join(HERE, "data", "summary_sfb.csv")

# The Path 3 panels borrow the mod_imc probe-pressure frame (2026-09-18). [C220]
MOD_IMC = os.path.join(os.path.dirname(os.path.dirname(HERE)), "mod_imc")
sys.path.insert(0, MOD_IMC)
import rw_panel as rw                                              # noqa: E402
from plot_probe_pressure import finish_path2_panel                 # noqa: E402

# ---------------------------------------------------------------- vocabulary
ROWS = ["intraC", "interC", "interD_nc", "interD_c", "interCD_nc", "interCD_c"]
ROW_LABEL = {                      # the cross-figure abbreviations, no hyphens
    "intraC": "IntraC", "interC": "InterC",
    "interD_nc": "InterD NC", "interD_c": "InterD C",
    "interCD_nc": "InterC/D NC", "interCD_c": "InterC/D C",
}
SFS = ["lookup", "alloc"]
OWNERS = ["host", "dev", "mix"]            # ds §2 `victim_owner`, fixed order
RELS = ["diff", "same", "same_set"]
SITES = ["home", "xsock"]                  # ds §2 `press_site` -- NOT an axis
CAMPAIGNS = ["normal", "quick"]            # ds §7 `campaign_kind`

# The device probe's ring geometry (ring_lines), per row. [C2]
RING_LINES = {"13": "8192", "10": "1024"}
RING_ROWS = frozenset({"interD_c", "interCD_c"})


# The rung-0 fallback: borrow the cha_rel twin's anchor. [C3]
def borrow_rung0(groups, line_key):
    """The rung-0 anchor for a line that has none: its `cha_rel` twin's.
    Returns (p0, lender_rel) or (None, None). [C4]
    """
    owner, rel, release = line_key
    for key2, pts2 in groups.items():
        o2, rel2, rls2 = key2
        if o2 != owner or rls2 != release or rel2 == rel:
            continue
        p0 = next((p for p in pts2 if p["rung"] == 0), None)
        if p0 is not None:
            return p0, rel2
    return None, None


# victim_owner values that stay at r13 even when --ring asks for r10. [C5]
RING_PIN_R13_OWNERS = frozenset({"dev"})


def ring_of(row, owner, want):
    """The ring geometry ONE line is drawn at. [C6]"""
    if row in RING_ROWS and owner in RING_PIN_R13_OWNERS:
        return RING_LINES["13"]
    return want if row in RING_ROWS else RING_LINES["13"]


# Colour = victim_owner, two colours (ds §7.5, v2). [C7]
OWNER_COLOR = {"host": "#236292", "dev": "#924239", "mix": "#bd8a20"}
# Who is pushing on SF X (victim_owner), and its display names. [C8]
OWNER_LABEL = {"host": "Host Core", "dev": "CXL Device",
               "mix": "Host + Device"}

# The gold `mix` line is not drawn (a retraction, 2026-08-26). [C9]
DRAW_MIX_OWNER = False

# The additive prediction: a model, drawn dotted in the panel ink, no marker. [C10]
PRED_LS = (0, (1.2, 1.6))
PRED_LABEL = "Additive Prediction"
# Residual marks: red slash where the model is above, red dot where below. [C11]
RESID_NS = 5.0
RESID_COLOR = "#c0392b"

# The path control (--rrq-ctl): press_site = xsock, its own figure. [C12]
CTL_SITE = "xsock"
CTL_COLOR = "#eb6834"
CTL_LABEL = "Cross-Socket"

# Every length below is in points on the canvas; `_dash` scales a dash tuple. [C13]
def _dash(pattern, s):
    off, seq = pattern
    return (off * s, tuple(v * s for v in seq))


# line style = cha_rel.  `diff` is the control: thinner and lighter so the
# eye reads same/same_set AGAINST it rather than alongside it.
def _rel_style(s=1.0):
    return {
        "diff":     dict(ls=_dash((0, (3, 1.5)), s), lw=0.7 * s, alpha=0.70,
                         marker="x"),
        "same":     dict(ls="-",                     lw=1.0 * s, alpha=1.00,
                         marker="o"),
        "same_set": dict(ls=_dash((0, (1, 1)), s),   lw=1.0 * s, alpha=1.00,
                         marker="s"),
    }


REL_STYLE = _rel_style()
# REL_LABEL: `Diff CHA`, not `Different CHA`. [C14]
REL_LABEL = {"diff": "Diff CHA", "same": "Same CHA", "same_set": "Same Sets"}
SF_LABEL = {"lookup": "Lookup", "alloc": "Alloc"}   # the panel tag's display form

# press_release: how the entry leaves SF X (part of the line key). [C15]
RELEASES = ["", "victim", "victim?", "flush", "cleanevict",
             "pinfit", "pinfit?"]
# RELEASE_LS: dash pattern only; width, alpha and marker stay with cha_rel. [C16]
RELEASE_LS = {"cleanevict": (0, (4.5, 1.2, 1, 1.2)),
              "pinfit":     (0, (1.0, 1.6))}
# UNWITNESSED: G14 failed, so the line's colour is not supported. [C17]
UNWITNESSED = ("victim?", "pinfit?")
STITCH_LS = (0, (1.2, 2.4))
STITCH_COLOR = "white"

MAIN_K = 128            # ds §7.5: the main figure shows one K; the K sweep is its own figure

# The pressure-pool width the twelve panels show (press_ncpu). [C18]
MAIN_NCPU = "16"
G1_FLOOR = 0.80         # ds G1
MS = 2.6                # marker size (pt); hollow = G1 < floor
MEW = 0.6               # marker edge width (pt) -- the hollow point's ring
# The TOR-residency witness: uncore clock converts occupancy/insert to ns. [C19]
UNCORE_GHZ = 2.3
# The witness line: same colour as its curve, thin and dashed. [C20]
WITNESS_LS = (0, (4, 2.5))
WITNESS_LW_FRAC = 0.55          # of the curve's own lw
WITNESS_ALPHA = 0.95


def tor_res_ns(pt):
    """The TOR residency at CHA X this point measured, in ns, or None (never 0). [C21]"""
    v = (pt.get("raw") or {}).get("chaX_occ_per_ins", "")
    if v in ("", None):
        return None
    return float(v) / UNCORE_GHZ


LW_MAIN = 1.0           # a measured line
LW_THIN = 0.7           # the `diff` control and the additive model
IQR_LW = 0.5
IQR_CAP = 1.2

# The two shipped renders draw the p25/p75 bars; --iqr is for the rest. [C22]
SHIPPED_SPREAD = True
SPINE_LW = ps.SPINE_LW  # swapped by design_style(); see _corner_zero
FS_TICK = ps.FS_TICK

# The one panel that carries the key. [C23]
KEY_PANEL = ("intraC", "alloc")

# One fixed y range for every panel (fallback only). [C24]
Y_FIXED = (-40.0, 1000.0)
Y_FIXED_TICKS = [0, 250, 500, 750, 1000]

# Every panel is scaled to its own data (2026-08-24). [C25]
Y_AUTO_ROWS = set(ROWS)

# Pinned y ranges per (row, press_sf) win over both. [C26]
Y_PANEL = {}

# The ladder an auto range rounds its top to, and its headroom. [C27]
Y_NICE_STEPS = (1.0, 1.2, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 8.0, 10.0)
Y_HEADROOM = 1.05

# One fixed x range: 0-15 GB/s in every panel. [C28]
X_FIXED = (0.0, 15.0)

# The merged 2x2: pairs of probe rows sharing one pinned y axis. [C29]
PAIRS = [("C", ["intraC", "interC"]),
         ("D", ["interD_c", "interCD_c"])]
# The RS-home row of each pair uses marker `x`. [C30]
PAIR_MARKER = {"intraC": "o", "interC": "x",
               "interD_c": "o", "interCD_c": "x"}
# Each row keeps its colour slot in path-specific panels. [C31]
PAIR_ROW_SLOT = {"intraC": 0, "interC": 1,
                 "interD_c": 0, "interCD_c": 1}
# Faceless markers (x, +) draw a failed point as their filled twin, white face. [C32]
FACELESS_TWIN = {"x": "X", "+": "P"}

# Per-curve colour on the merged 2x2 only. [C33]
PAIR_CURVE_COLOR = {
    (0, "host", "same"): "#005a87", (0, "host", "diff"): "#2d96c3",
    (1, "host", "same"): "#4b691e", (1, "host", "diff"): "#87964b",
    (0, "dev",  "same"): "#872d5a", (0, "dev",  "diff"): "#b46987",
    (1, "dev",  "same"): "#693cc3", (1, "dev",  "diff"): "#9678ff",
}
# Short owner / relation names in the per-curve key. [C34]
PAIR_OWNER_SHORT = {"host": "Host", "dev": "Dev", "mix": "Mix"}
PAIR_REL_SHORT = {"diff": "Diff", "same": "Same", "same_set": "Sets"}


def pair_curve_color(slot, owner, rel):
    """The merged sheet's colour for one curve; OWNER_COLOR for anything the
    eight-slot table has never heard of (`mix`, `same_set` -- neither is drawn
    on this sheet today, and a KeyError here would be a crash rather than a
    figure with one odd line in it)."""
    return PAIR_CURVE_COLOR.get((slot, owner, rel), OWNER_COLOR.get(owner, INK))


# The four pinned y ranges of the merged 2x2, per ring geometry. [C35]
PAIR_YLIM_BY_RING = {
    "8192": {
        ("C", "lookup"): (96.0,   [0, 30, 60, 90]),
        ("C", "alloc"):  (170.0,  [0, 50, 100, 150]),
        ("D", "lookup"): (96.0,   [0, 30, 60, 90]),
        ("D", "alloc"):  (7600.0, [0, 2000, 4000, 6000]),
    },
    "1024": {
        ("C", "lookup"): (96.0,   [0, 30, 60, 90]),
        ("C", "alloc"):  (170.0,  [0, 50, 100, 150]),
        ("D", "lookup"): (96.0,   [0, 30, 60, 90]),
        ("D", "alloc"):  (7600.0, [0, 2000, 4000, 6000]),
    },
}
PAIR_YLIM = PAIR_YLIM_BY_RING["8192"]      # main() rebinds it for --ring
#: gutter below zero as a fraction of the top.  A delta-0 control is a RESULT
#: ("this victim felt nothing") and has to float above the bottom spine.
PAIR_Y_GUTTER = 0.06
# (End-label constants removed: the merged 2x2 writes no numbers.) [C36]


# press_release values with no dash and no key entry on the merged 2x2. [C37]
PAIR_PLAIN_RELEASE = frozenset({"cleanevict"})

# Single lines the merged 2x2 does not draw. [C38]
PAIR_DROP_LINES = frozenset({
    ("interC", "lookup", "dev", "diff", ""),
    ("interC", "lookup", "dev", "same", ""),
})
#: the releases whose dash pattern is suppressed RIGHT NOW.  Empty by default;
#: draw_preview_pairs swaps PAIR_PLAIN_RELEASE in for the merged sheet only.
PLAIN_RELEASES = frozenset()

# Every panel carries its own per-curve key; its corner per panel. [C39]
PAIR_LEGEND_LOC = {("C", "lookup"): "upper left", ("C", "alloc"): "upper right",
                   ("D", "lookup"): "upper left", ("D", "alloc"): "lower right"}
# No key title and no number anywhere on the sheet. [C40]
PAIR_ROW_LABEL = {"interD_c": "InterD", "interCD_c": "InterC/D"}
# PAIR_FIELD_SEP: key entry fields joined by `_`. [C41]
PAIR_FIELD_SEP = "_"

# The mixture row (--mixture): a third row, x is not bandwidth. [C42]
MIX_CSV = os.path.join(HERE, "data", "summary_mixture.csv")
MIX_X = (20.4, 34.0)            # 21 .. 32 measured; room right of 32 for its end label
MIX_XTICKS = [21, 24, 27, 30, 33]
#: left panel, pinned like PAIR_YLIM: the device reaches +428 (P = 32), and a
#: top of exactly 450 would put its marker on a tick line, so 480.
MIX_YLIM_LAT = (480.0, [0, 150, 300, 450])
#: right panel, log: 36 /s (P = 21, ambient) .. 8.3e7 /s (P = 32).  The floor
#: is 20, not 30, so the corner-to-first-tick gap holds the scale-break mark.
MIX_YLIM_EV = (20.0, 2.0e8)
MIX_EV_TICKS = [1e2, 1e4, 1e6, 1e8]
MIX_EV_TICKLABELS = ["100", "10k", "1M", "100M"]
#: the working value of the set's ways (24 vs 25 is open --
#: local_sf_capacity_cross_rig.md §4.3); drawn as a reference, not a result.
MIX_WAYS = 25
# Mixture row tag positions (measured). [C43]
MIX_TAG_LOC = {"lat": "center right", "ev": "lower right"}
MIX_LABEL = {"host": "Host Core · vs device parked",
             "dev": "CXL Device · vs t_hit 120 ns",
             "pool": "Host Pin Pool · rung 10 (= rung 0)"}
MIX_XLABEL = "Host Ways per SF Set (P)"
#: the mixture row's right panel names a different quantity from every other
#: panel on the sheet, which is why a sheet-level y title could never serve it.
MIX_EV_YLABEL = "SF Evictions (/s)"

# Single-panel files go under sub_fig/. [C44]
SUBFIG_DIR = "sub_fig"
DEMO_PREFIX = "demo_"
CTL_STEM = "sfb_rrq_ctl_"
MAIN_STEM = "sfb_"

# A small gutter below zero on auxiliary plots (display only). [C45]
ZERO_GUTTER_FRAC = 0.04

# layout numbers -- every one measured, see log.md §3
TOP_PAD_IN = 0.04
DEMO_WATERMARK = "SYNTHETIC LAYOUT PREVIEW - NOT DATA"
NOTE_WRAP = 78          # the annotated rendering's footnote, characters/line
NOTE_FS = 5.5           # it is not a paper figure, so it may sit under FS_FLOOR
NOTE_LINE_IN = 0.085    # measured line pitch of NOTE_FS text at this width

# Reading a v1 summary (schema 4): the ds §7 owner mapping. [C46]
V1_OWNER_MAP = {"home": ("host", "home"),
                "xsock": ("host", "xsock"),
                "dev": ("dev", "home")}


# ------------------------------------------------------------------- data
def read_rows(path):
    with open(path, newline="") as f:
        rd = csv.DictReader(f)
        v1 = rd.fieldnames is not None and "victim_owner" not in rd.fieldnames
        if v1:
            print("%s: v1 summary (press_owner); mapped by ds §7 -- re-extract "
                  "before the paper figure" % os.path.basename(path),
                  file=sys.stderr)
        out = []
        for i, r in enumerate(rd, start=2):
            if v1:
                owner_v1 = r["press_owner"]
                if owner_v1 not in V1_OWNER_MAP:
                    raise SystemExit("%s line %d: press_owner=%r is not one of "
                                     "%s" % (path, i, owner_v1, sorted(V1_OWNER_MAP)))
                owner, site = V1_OWNER_MAP[owner_v1]
            else:
                owner = r["victim_owner"]
                site = r.get("press_site") or "home"
            release = r.get("press_release", "")
            campaign = r.get("campaign_kind") or "normal"
            # Every column that becomes a drawing channel is checked here. [C47]
            for name, val, allowed in (("press_sf", r["press_sf"], SFS),
                                       ("victim_owner", owner, OWNERS),
                                       ("press_site", site, SITES),
                                       ("press_release", release, RELEASES),
                                       ("campaign_kind", campaign, CAMPAIGNS),
                                       ("cha_rel", r["cha_rel"], RELS)):
                if val not in allowed:
                    raise SystemExit("%s line %d: %s=%r is not one of %s -- the "
                                     "figure's vocabulary and the CSV's have "
                                     "drifted apart" % (path, i, name, val, allowed))
            out.append(dict(
                row=r["row"], sf=r["press_sf"], owner=owner, site=site,
                release=release, campaign=campaign, rel=r["cha_rel"],
                k=int(r["same_set_k"]) if r.get("same_set_k") else None,
                rung=int(r["rung"]), bps=float(r["press_bytes_per_s"]),
                p50=float(r["p50_ns"]),
                p25=float(r["p25_ns"]) if r.get("p25_ns") else None,
                p75=float(r["p75_ns"]) if r.get("p75_ns") else None,
                g1=float(r["g1"]) if r.get("g1") else None,
                n=int(r["n_samples"]) if r.get("n_samples") else None,
                ncpu=r.get("press_ncpu", ""),
                hint=r.get("press_hint", ""),
                ring=r.get("ring_lines", ""),
                # Schema 8 byte rates: empty means None, not 0. [C48]
                bps_host=(float(r["press_bytes_per_s_host"])
                          if r.get("press_bytes_per_s_host") else None),
                bps_dev=(float(r["press_bytes_per_s_dev"])
                         if r.get("press_bytes_per_s_dev") else None),
                mix_r=(float(r["mix_ratio"]) if r.get("mix_ratio") else None),
                # The whole CSV row, kept verbatim for the point table. [C49]
                raw=dict(r),
            ))
    return out


def select_rows(rows, *, ctl, campaign, ring, drop_mix=not DRAW_MIX_OWNER):
    """The rows one invocation draws: one press_site, one campaign_kind,
    one ring geometry per row. [C50]
    """
    want_site = CTL_SITE if ctl else "home"
    kept = []
    for r in rows:
        if r["site"] != want_site or r["campaign"] != campaign:
            continue
        if drop_mix and r["owner"] == "mix":
            continue
        if r["ring"] != ring_of(r["row"], r["owner"], ring):
            continue
        kept.append(r)
    return kept


def lines_for(rows, row, sf, k_main):
    """Group the CSV rows of one panel into lines keyed (owner, rel, release). [C51]"""
    groups = {}
    for r in rows:
        if r["row"] != row or r["sf"] != sf:
            continue
        if r["rel"] == "same_set" and r["k"] != k_main:
            continue
        groups.setdefault((r["owner"], r["rel"], r["release"]), []).append(r)
    for key, pts in list(groups.items()):
        widths = {p["ncpu"] for p in pts}
        if len(widths) > 1:
            if MAIN_NCPU not in widths:
                raise SystemExit(
                    "%s/%s %s: press_ncpu splits into %s and none is the main "
                    "width %r -- the panel would draw a line across several "
                    "pool widths" % (row, sf, key, sorted(widths), MAIN_NCPU))
            groups[key] = [p for p in pts if p["ncpu"] == MAIN_NCPU]
        # press_hint has no drawing channel: two hints under one key are refused. [C52]
        hints = {p["hint"] for p in pts}
        if len(hints) > 1:
            raise SystemExit(
                "%s/%s %s: press_hint splits into %s -- the panel has no "
                "channel for it and would draw one line across both"
                % (row, sf, key, sorted(hints)))
    for key in groups:
        groups[key].sort(key=lambda r: r["rung"])
    return groups


# EXTRAP_TOL: how far past a pure curve the prediction may clamp. [C53]
EXTRAP_TOL = 0.01


def _interp(xs, ys, x):
    """Linear interpolation of a measured curve at @x, or None outside it
    (no extrapolation beyond EXTRAP_TOL). [C54]
    """
    if not xs:
        return None
    tol = EXTRAP_TOL * max(abs(x), 1e-12)
    if x < xs[0] - tol or x > xs[-1] + tol:
        return None
    if x <= xs[0]:
        return ys[0]
    if x >= xs[-1]:
        return ys[-1]
    for i in range(1, len(xs)):
        if x <= xs[i] + 1e-9:
            x0, x1, y0, y1 = xs[i - 1], xs[i], ys[i - 1], ys[i]
            if x1 - x0 < 1e-12:
                return y0
            return y0 + (y1 - y0) * (x - x0) / (x1 - x0)
    return ys[-1]


def _pure_curve(groups, owner, rel):
    """(xs, deltas) of the PURE line of one owner at this cha_rel, or None. [C55]"""
    want = {"host": {"victim"}, "dev": {"cleanevict"}}[owner]
    hits = [k for k in groups
            if k[0] == owner and k[1] == rel and k[2] in want]
    if len(hits) != 1:
        return None
    pts = sorted(groups[hits[0]], key=lambda p: p["bps"])
    p0 = next((p for p in pts if p["rung"] == 0), None)
    if p0 is None:
        return None
    return ([p["bps"] / 1e9 for p in pts],
            [p["p50"] - p0["p50"] for p in pts])


def additive_prediction(groups, rel, mix_pts):
    """ds §2's `Delta_add`, evaluated at each point of the `mix` line.
    Returns (xs, ys, skipped). [C56]
    """
    ch = _pure_curve(groups, "host", rel)
    cd = _pure_curve(groups, "dev", rel)
    if ch is None or cd is None:
        return None, None, len(mix_pts)
    xs, ys, skipped = [], [], 0
    for p in mix_pts:
        tot = p["bps"] / 1e9
        bh, bd = p.get("bps_host"), p.get("bps_dev")
        if bh is None or bd is None:
            r = p.get("mix_r")
            if r is None:
                skipped += 1
                continue
            bh, bd = tot * (1.0 - r) * 1e9, tot * r * 1e9
        dh = _interp(ch[0], ch[1], bh / 1e9)
        dd = _interp(cd[0], cd[1], bd / 1e9)
        if dh is None or dd is None:
            skipped += 1
            continue
        xs.append(tot)
        ys.append(dh + dd)
    return xs, ys, skipped


def any_residual_mark(rows):
    """Would ANY panel of this selection draw a residual mark (|residual| past
    RESID_NS)?  The legend entry for those marks is conditional on it -- see
    legend_key_handles()."""
    for row in ROWS:
        for sf in SFS:
            groups = lines_for(rows, row, sf, MAIN_K)
            for key in groups:
                if key[0] != "mix":
                    continue
                pts = sorted(groups[key], key=lambda p: p["rung"])
                p0 = next((p for p in pts if p["rung"] == 0), None)
                if p0 is None:
                    continue
                px, py, _ = additive_prediction(groups, key[1], pts)
                if px is None:
                    continue
                pred = dict(zip(px, py))
                for p in pts:
                    pa = pred.get(p["bps"] / 1e9)
                    if pa is not None and abs((p["p50"] - p0["p50"]) - pa) >= RESID_NS:
                        return True
    return False


def any_g1_fail(rows):
    """Would ANY point of this selection be drawn hollow (g1 < G1_FLOOR)? [C57]"""
    return any(r["g1"] is not None and r["g1"] < G1_FLOOR for r in rows)


def line_order(groups):
    """The keys of one panel in drawing order: owner, then cha_rel, then release. [C58]"""
    return sorted(groups, key=lambda k: (OWNERS.index(k[0]), RELS.index(k[1]),
                                         RELEASES.index(k[2])))


def line_style(rel, release):
    """The line's dash pattern from cha_rel, overridden by press_release. [C59]"""
    st = dict(REL_STYLE[rel])
    # A `pinfit?` line keeps its twin's dotted pattern AND gets the stitches:
    # the doubt is about the gate, not about which line it is.
    base = release.rstrip("?")
    if base not in PLAIN_RELEASES:
        st["ls"] = RELEASE_LS.get(base, st["ls"])
    return st


def line_color(owner, ctl):
    return CTL_COLOR if ctl else OWNER_COLOR[owner]


def _band(pts):
    """p25/p75 of each point, or None if ANY point lacks SAMPLE quartiles.
    Refuses to substitute anything: a bar drawn from the wrong quantity is
    worse than no bar."""
    if any(p["p25"] is None or p["p75"] is None for p in pts):
        return None
    return [(p["p25"], p["p75"]) for p in pts]


def set_delta_ylim(ax, ylim=None, *, fixed_ticks=False):
    """Set y limits for delta plots while keeping y=0 above the bottom spine. [C60]"""
    if ylim is not None:
        lo, hi = ylim
    else:
        lo, hi = ax.get_ylim()
        if lo >= 0.0 and hi > 0.0:
            lo = -ZERO_GUTTER_FRAC * hi
        else:
            lo = min(lo, 0.0)
    ax.set_ylim(lo, hi)
    if fixed_ticks:
        ax.set_yticks(Y_FIXED_TICKS)


def _nice_top(v):
    """Round v up to the next 1/2/2.5/5 x 10^k, so an auto range's ticks land
    on round numbers.  v <= 0 has no ceiling to find; the caller never asks."""
    if v <= 0:
        return 1.0
    k = math.floor(math.log10(v))
    for step in Y_NICE_STEPS:
        top = step * (10.0 ** k)
        if top >= v - 1e-9:
            return top
    return 10.0 ** (k + 1)


def panel_ylim(row, sf, ys, *, explicit=None):
    """The (lo, hi, fixed_ticks) this panel draws in (pinned > auto > fixed). [C61]"""
    if explicit is not None:
        return explicit[0], explicit[1], False
    if (row, sf) in Y_PANEL:
        lo, hi = Y_PANEL[(row, sf)]
        return lo, hi, False
    if row in Y_AUTO_ROWS and ys:
        hi = _nice_top(max(ys) * Y_HEADROOM)
        # the same gutter ratio the shared window uses (40 / 1000), so a
        # delta-0 control floats off the bottom spine here too
        lo = min(0.0, min(ys)) - ZERO_GUTTER_FRAC * hi
        return lo, hi, False
    return Y_FIXED[0], Y_FIXED[1], True


def legend_key_handles(rows, *, ctl=False):
    """The single shared key as (handles, labels): every channel that appears
    anywhere in the selection, colour then style then release. [C62]
    """
    owners, rels, releases = set(), set(), set()
    for r in rows:
        if r["rel"] == "same_set" and r["k"] != MAIN_K:
            continue
        owners.add(r["owner"])
        rels.add(r["rel"])
        releases.add(r["release"])
    if ctl:
        hs = [Line2D([], [], color=CTL_COLOR, lw=LW_MAIN)]
        ls = [CTL_LABEL]
    else:
        hs = [Line2D([], [], color=OWNER_COLOR[o], lw=LW_MAIN)
              for o in OWNERS if o in owners]
        ls = [OWNER_LABEL[o] for o in OWNERS if o in owners]
    for r in RELS:
        if r not in rels:
            continue
        hs.append(Line2D([], [], color=INK, ls=REL_STYLE[r]["ls"],
                         lw=REL_STYLE[r]["lw"],
                         marker=REL_STYLE[r]["marker"], ms=MS, mfc=INK))
        ls.append(REL_LABEL[r] + (f", K={MAIN_K}" if r == "same_set" else ""))
    if "cleanevict" in releases and "cleanevict" not in PLAIN_RELEASES:
        hs.append(Line2D([], [], color=INK, ls=RELEASE_LS["cleanevict"], lw=LW_MAIN))
        ls.append("CleanEvict")
    if releases & {"pinfit", "pinfit?"} and "pinfit" not in PLAIN_RELEASES:
        hs.append(Line2D([], [], color=INK, ls=RELEASE_LS["pinfit"], lw=LW_MAIN))
        ls.append("PinFit")
    # The MODEL's entry.  Present only where a mixture line is (ds §7.5):
    # every other panel would be explaining a channel it does not spend.
    if "mix" in owners:
        hs.append(Line2D([], [], color=INK, ls=PRED_LS, lw=LW_THIN))
        ls.append(PRED_LABEL)
        # Residual marks get a key entry only when one is drawn. [C63]
        if any_residual_mark(rows):
            hs.append((Line2D([], [], color=RESID_COLOR, ls="none",
                              marker=(2, 0, 20), ms=MS * 2.0, mew=MEW * 1.5),
                       Line2D([], [], color=RESID_COLOR, ls="none", marker=".",
                              ms=MS * 1.5)))
            ls.append("Model Over / Under")
    if releases & set(UNWITNESSED):
        hs.append((Line2D([], [], color=INK, ls="-", lw=LW_MAIN),
                   Line2D([], [], color=STITCH_COLOR, ls=STITCH_LS,
                          lw=LW_MAIN * 0.9)))
        ls.append("G14/G16 Failed")
    # ONLY WHEN A HOLLOW MARKER IS ACTUALLY DRAWN -- see any_g1_fail().
    if any_g1_fail(rows):
        hs.append(Line2D([], [], color=INK, ls="none", marker="o", ms=MS,
                         mfc="white", mew=MEW))
        ls.append("G1 Failed")
    return hs, ls


# ------------------------------------------------------------------- demo
def synth_rows(campaign="normal", ring=None):
    """Synthetic rows for the LAYOUT preview only.  Nothing here is a prediction. [C64]"""
    import random
    rnd = random.Random(7)
    GIB = 1024.0 ** 3
    host_rungs = [0, 2, 5, 10, 20, 25]           # GiB/s targets, `same` ceiling ~25
    dev_rungs = [0, 25, 50, 100, 200, 300]       # Mop/s
    base = {"intraC": 68.0, "interC": 154.0, "interD_nc": 590.0, "interD_c": 610.0,
            "interCD_nc": 790.0, "interCD_c": 810.0}
    out = []
    for row in ROWS:
        ls_home = row in ("intraC", "interD_nc", "interD_c")
        for sf in SFS:
            for owner in OWNERS:
                if owner == "dev" and not ls_home:
                    continue          # ds §3.4: the device is remote to an RS home
                # `dev` under alloc is two lines: the victim cell and its
                # no-victim cleanevict control (ds §3.4).
                releases = [""] if sf == "lookup" else (
                    ["victim", "pinfit", "cleanevict"] if owner == "dev"
                    else ["victim"])
                for release in releases:
                    # one line carries the G14 failure, so its style is visible
                    if (release == "victim" and owner == "dev"
                            and row == "interD_c"):
                        release = UNWITNESSED[0]
                    for site in SITES:
                        if site == CTL_SITE and (
                                owner == "dev"
                                or release in ("cleanevict", "pinfit")):
                            continue      # xsock only pairs with host (ds §2)
                        for rel in RELS:
                            if rel == "same_set" and (owner != "host" or sf != "lookup"):
                                continue
                            ks = ([512, 128, 32] if rel == "same_set"
                                  else [None])
                            rungs = dev_rungs if owner == "dev" else host_rungs
                            for kk in ks:
                                for i, rg in enumerate(rungs):
                                    bps = rg * 64e6 if owner == "dev" else rg * GIB
                                    x = bps / 1e9
                                    rise = {"diff": 0.0, "same": 0.18,
                                            "same_set": 0.55}[rel] * (x / 25.0) ** 2 * 40
                                    if rel == "same_set" and kk:
                                        rise *= {512: 0.7, 128: 1.0, 32: 1.6}[kk]
                                    if site == CTL_SITE:
                                        rise *= 1.6
                                    p50 = base[row] + rise + rnd.gauss(0, 0.6)
                                    iqr = 3.0 + 0.15 * rise
                                    g1 = 0.93 - (0.3 if (owner == "dev" and i >= 4) else 0)
                                    out.append(dict(
                                        row=row, sf=sf, owner=owner, site=site,
                                        release=release, campaign=campaign,
                                        rel=rel, k=kk, rung=i, bps=bps, p50=p50,
                                        p25=p50 - iqr * 0.45, p75=p50 + iqr * 0.55,
                                        g1=g1, n=4000, ncpu=MAIN_NCPU,
                                        # The layout preview is drawn at the requested ring geometry. [C65]
                                        ring=(ring or RING_LINES["13"]),
                                        # ds §3.4 hints per line. [C66]
                                        hint=("" if owner != "dev" else
                                              ("RdOwn" if release.startswith("victim")
                                               else "RdShared"))))
    return out


# End-of-curve labels: the delta at each line's top-bandwidth point. [C67]
FS_END = FS_ANNOT       # 6.5 pt -- the in-plot value-label size (PLOT_STYLE §4)
END_HALO_PT = 0.8       # white halo around the digits, points, so a label that
                        # lands on a gridline or a neighbouring curve still reads
END_ZORDER = 6          # ladder: grid 0, lines 4, markers 5, THIS, legend 10
# Candidate placements for an end label, tried in order. [C68]
END_OFFSETS = (
    (3.5, 0.0, "left", "center"),
    (3.5, 3.5, "left", "bottom"),
    (3.5, -3.5, "left", "top"),
    (-3.5, 0.0, "right", "center"),
    (-3.5, 3.5, "right", "bottom"),
    (-3.5, -3.5, "right", "top"),
    (0.0, 4.5, "center", "bottom"),
    (0.0, -4.5, "center", "top"),
    (11.0, 0.0, "left", "center"),
    (3.5, -9.0, "left", "top"),
    (-3.5, -9.0, "right", "top"),
    (0.0, -9.5, "center", "top"),
    (3.5, 9.0, "left", "bottom"),
    (-3.5, 9.0, "right", "bottom"),
    (3.5, -15.0, "left", "top"),
    (-3.5, -15.0, "right", "top"),
    (0.0, -15.5, "center", "top"),
)
# END_OUT_COST: ink outside the frame costs 20x an in-frame collision. [C69]
END_OUT_COST = 20.0
# END_MARKER_KEEP_PT: a label never lands on another line's end marker. [C70]
END_MARKER_KEEP_PT = MS / 2.0 + 1.2


def end_label_text(v):
    """The delta as printed: signed, and only as precise as it needs to be. [C71]"""
    a = abs(v)
    if a < 5e-3:
        return "0"
    if a >= 10:
        return "%+.0f" % v
    if a >= 1:
        return "%+.1f" % v
    return "%+.2f" % v


def _overlap_area(a, b):
    dx = min(a.x1, b.x1) - max(a.x0, b.x0)
    dy = min(a.y1, b.y1) - max(a.y0, b.y0)
    return dx * dy if dx > 0 and dy > 0 else 0.0


def _end_text(ax, item, dx, dy, ha, va):
    return ax.annotate(item["text"], xy=(item["x"], item["y"]),
                       xytext=(dx, dy), textcoords="offset points",
                       ha=ha, va=va, fontsize=FS_END, color=item["color"],
                       zorder=END_ZORDER, clip_on=False, annotation_clip=False,
                       bbox=dict(fc="white", ec="none", alpha=0.72,
                                 pad=END_HALO_PT))


# END_CURVE_COST: a label costs per px^2 of curve ink it covers. [C72]
END_CURVE_COST = 8.0


def _seg_len_in_box(p0, p1, bb):
    """Length of segment p0->p1 inside `bb`, in pixels (Liang-Barsky clip)."""
    (x0, y0), (x1, y1) = p0, p1
    dx, dy = x1 - x0, y1 - y0
    t0, t1 = 0.0, 1.0
    for pp, qq in ((-dx, x0 - bb.x0), (dx, bb.x1 - x0),
                   (-dy, y0 - bb.y0), (dy, bb.y1 - y0)):
        if pp == 0:
            if qq < 0:
                return 0.0
            continue
        r = qq / pp
        if pp < 0:
            if r > t1:
                return 0.0
            t0 = max(t0, r)
        else:
            if r < t0:
                return 0.0
            t1 = min(t1, r)
    return math.hypot(dx, dy) * max(0.0, t1 - t0)


def _curve_ink(ax):
    """Every drawn curve of `ax` as (p0, p1, width_px) display-space segments. [C73]"""
    segs = []
    for ln in ax.get_lines():
        if not ln.get_visible() or ln.get_linestyle() in ("none", "None"):
            continue
        xy = ln.get_xydata()
        if len(xy) < 2:
            continue
        pts = ax.transData.transform(xy)
        w = max(ln.get_linewidth(), 0.5) * ax.figure.dpi / 72.0
        segs.extend((tuple(a), tuple(b), w) for a, b in zip(pts[:-1], pts[1:]))
    return segs


def place_end_labels(fig, panels):
    """Write each line's end delta beside its highest-bandwidth point. [C74]"""
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    halo = END_HALO_PT * fig.dpi / 72.0
    for ax, ends, obstacles in panels:
        axbb = ax.get_window_extent(rend)
        blocked = []
        for art in obstacles:
            try:
                blocked.append(art.get_window_extent(rend))
            except Exception:       # an artist with no extent is not an obstacle
                continue
        # Every line's last point is a keep-out box, so a label never sits on
        # a neighbour's marker.
        ink = _curve_ink(ax)
        keep = END_MARKER_KEEP_PT * fig.dpi / 72.0
        marks = {}
        for item in ends:
            px, py = ax.transData.transform((item["x"], item["y"]))
            marks[id(item)] = Bbox.from_extents(px - keep, py - keep,
                                                px + keep, py + keep)
        # Rightmost point first: it gets the contested right flank. [C75]
        for item in sorted(ends, key=lambda e: (-e["x"], -abs(e["y"]))):
            near = [b for k, b in marks.items() if k != id(item)]
            best = None
            for dx, dy, ha, va in END_OFFSETS:
                t = _end_text(ax, item, dx, dy, ha, va)
                bb = t.get_window_extent(rend).padded(halo)
                out = bb.width * bb.height - _overlap_area(bb, axbb)
                cost = END_OUT_COST * max(0.0, out)
                cost += sum(_overlap_area(bb, o) for o in blocked)
                cost += sum(_overlap_area(bb, o) for o in near)
                cost += END_CURVE_COST * sum(
                    _seg_len_in_box(p0, p1, bb) * w for p0, p1, w in ink)
                if best is None or cost < best[0]:
                    best = (cost, dx, dy, ha, va, bb)
                t.remove()
                if cost <= 0.0:
                    break
            if best is None:
                continue
            _cost, dx, dy, ha, va, bb = best
            _end_text(ax, item, dx, dy, ha, va)
            blocked.append(bb)


def plot_lines(ax, rows, probe_rows, sf, *, ctl, iqr, marker_of=None,
               color_of=None, style_of=None, witness=False, witness_ax=None):
    """Draw every line of `probe_rows` x `sf` on `ax` (one copy for the
    twelve-panel matrix and the merged panels).  Returns (ends, boxes). [C76]
    """
    drawn = []          # every y this panel puts on the canvas, for panel_ylim
    plan = []           # (probe row, line_key, pts, p0, xs, ys), in line_order
    baselines = {}
    preds = []          # (row, rel, pred_xs, pred_ys, mix_xs, mix_ys)
    for row in probe_rows:
        groups = lines_for(rows, row, sf, MAIN_K)
        for line_key in line_order(groups):
            owner, rel, release = line_key
            pts = groups[line_key]
            p0 = next((p for p in pts if p["rung"] == 0), None)
            lender = None
            if p0 is None:
                # A gated-away rung 0 borrows the cha_rel twin's anchor. [C77]
                p0, lender = borrow_rung0(groups, line_key)
                if p0 is None:
                    raise SystemExit(
                        f"{row}/{sf}/{owner}/{rel}/{release or 'none'}: no "
                        "rung-0 anchor, and no cha_rel twin has one either")
                print("[base] %s/%s/%s/%s: rung 0 was gated away -- anchored on "
                      "the `%s` twin's %.2f ns (see log.md C3)"
                      % (row, sf, owner, rel, lender, p0["p50"]), file=sys.stderr)
            baselines.setdefault(row, p0["p50"])
            xs = [p["bps"] / 1e9 for p in pts]
            ys = [p["p50"] - p0["p50"] for p in pts]
            drawn.extend(ys)
            plan.append((row, line_key, pts, p0, xs, ys, lender))
            # The additive prediction, built beside the mixture line. [C78]
            if owner == "mix":
                px, py, nskip = additive_prediction(groups, rel, pts)
                if px is None:
                    print("[mix] %s/%s %s: no additive prediction -- this "
                          "panel is missing a PURE line (host `victim` and "
                          "dev `cleanevict` are both required)"
                          % (row, sf, rel), file=sys.stderr)
                else:
                    if nskip:
                        print("[mix] %s/%s %s: %d of %d mixture points fall "
                              "outside a pure line's measured range and get "
                              "no prediction (never extrapolated, ds §10 "
                              "item 4)" % (row, sf, rel, nskip, len(pts)),
                              file=sys.stderr)
                    drawn.extend(py)
                    preds.append((row, rel, px, py, xs, ys))

    # The flattest line is drawn last. [C79]
    span = lambda e: max(e[5]) - min(e[5])
    rank = {id(e): i for i, e in enumerate(sorted(plan, key=span, reverse=True))}
    zstep = 0.8 / max(1, len(plan))

    ends = []           # (x, y, text, colour) of each line's top-BW point
    curves = []         # one record per line drawn, for a per-curve key
    for entry in plan:
        row, line_key, pts, p0, xs, ys, lender = entry
        owner, rel, release = line_key
        z = rank[id(entry)] * zstep
        st = (line_style(rel, release) if style_of is None
              else style_of(owner, rel, release))
        marker = (st["marker"] if marker_of is None else
                  marker_of(row, rel) if callable(marker_of) else marker_of[row])
        col = (color_of(row, owner, rel, release) if color_of
               else line_color(owner, ctl))
        # The witness series: the curve's TOR residency delta from its rung 0. [C80]
        r0 = tor_res_ns(p0)
        res = [(None if (r0 is None or tor_res_ns(p) is None)
                else tor_res_ns(p) - r0) for p in pts]
        curves.append(dict(row=row, owner=owner, rel=rel, release=release,
                           color=col, marker=marker, ls=st["ls"], lw=st["lw"],
                           alpha=st["alpha"], base=p0["p50"], pts=pts,
                           base_from=(lender or ""), xs=list(xs), ys=list(ys),
                           res_ns=list(res),
                           res_base_ns=r0))
        ax.plot(xs, ys, color=col, ls=st["ls"], lw=st["lw"], alpha=st["alpha"],
                zorder=4 + z, solid_capstyle="round")
        if release in UNWITNESSED:
            # white stitches punched through the line: the p50 is measured, the
            # victim_owner the colour claims is not (ds G14).
            ax.plot(xs, ys, color=STITCH_COLOR, ls=STITCH_LS, lw=st["lw"] * 0.9,
                    zorder=4 + z + 0.5 * zstep, solid_capstyle="butt")
        if marker:
            for p, x, y in zip(pts, xs, ys):
                ok = (p["g1"] is None) or (p["g1"] >= G1_FLOOR)
                mk = marker if ok else FACELESS_TWIN.get(marker, marker)
                ax.plot([x], [y], marker=mk, ms=MS, mew=MEW,
                        mec=col, mfc=(col if ok else "white"), ls="none",
                        zorder=5 + z)
        if witness and any(v is not None for v in res):
            # The witness: same colour, thinner, dashed, under the measured line. [C81]
            wx = [x for x, v in zip(xs, res) if v is not None]
            wy = [v for v in res if v is not None]
            wax = ax if witness_ax is None else witness_ax
            wax.plot(wx, wy, color=col, ls=WITNESS_LS,
                     lw=st["lw"] * WITNESS_LW_FRAC, alpha=WITNESS_ALPHA,
                     zorder=3.2 + z, solid_capstyle="butt")
            if witness_ax is None:
                drawn.extend(wy)
        # The top-bandwidth point, for the end label. [C82]
        i_top = max(range(len(xs)), key=lambda j: xs[j])
        if xs[i_top] > 0:
            # `v` is the true delta; `y` is only the anchor. [C83]
            ends.append(dict(x=xs[i_top], y=ys[i_top], v=ys[i_top],
                             text=end_label_text(ys[i_top]), color=col,
                             xs=list(xs), ys=list(ys)))
        if iqr:
            band = _band(pts)
            if band is not None:
                lo = [y - (b[0] - p0["p50"]) for y, b in zip(ys, band)]
                hi = [(b[1] - p0["p50"]) - y for y, b in zip(ys, band)]
                drawn.extend(b[0] - p0["p50"] for b in band)
                drawn.extend(b[1] - p0["p50"] for b in band)
                ax.errorbar(xs, ys, yerr=[lo, hi], fmt="none", ecolor=col,
                            elinewidth=IQR_LW, capsize=IQR_CAP, capthick=IQR_LW,
                            alpha=0.9, zorder=3 + z)

    # The prediction and its residuals, drawn last and thinnest. [C84]
    for row, rel, px, py, mx, my in preds:
        ax.plot(px, py, color=INK, ls=PRED_LS, lw=LW_THIN, alpha=0.85,
                marker="none", zorder=3.5, solid_capstyle="butt")
        mix_at = dict(zip(mx, my))
        for x, yp in zip(px, py):
            ym = mix_at.get(x)
            if ym is None:
                continue
            resid = ym - yp                    # measurement minus model
            if abs(resid) < RESID_NS:
                continue
            if resid < 0:
                # the model is ABOVE the measurement: a red slash over it
                ax.plot([x], [ym], marker=(2, 0, 20), ms=MS * 2.4,
                        mec=RESID_COLOR, mew=0.9, ls="none", zorder=6)
            else:
                # the model is BELOW: a red dot under it
                ax.plot([x], [ym], marker=".", ms=MS * 1.5, mec=RESID_COLOR,
                        mfc=RESID_COLOR, ls="none", zorder=6)
    return drawn, ends, baselines, curves


def draw_panel_axes(rows, row, sf, *, ax, iqr, demo, ctl=False,
                    key=None, ylim=None):
    drawn, ends, baselines, _curves = plot_lines(ax, rows, [row], sf, ctl=ctl, iqr=iqr)
    baseline = baselines.get(row)

    ax.set_xlim(*X_FIXED)
    ax.xaxis.set_major_locator(MaxNLocator(nbins=5, integer=True))
    ax.yaxis.set_major_locator(MaxNLocator(nbins=4))
    ylo, yhi, fixed = panel_ylim(row, sf, drawn, explicit=ylim)
    set_delta_ylim(ax, (ylo, yhi), fixed_ticks=fixed)
    if drawn and not fixed and (row, sf) not in Y_PANEL and ylim is None:
        # say what the auto fit chose, so a range can later be pinned into
        # Y_PANEL from a measured number instead of a guess
        print(f"[y auto] {row}/{sf}: data {min(drawn):.1f}..{max(drawn):.1f} ns"
              f"  ->  ylim ({ylo:.0f}, {yhi:.0f})", file=sys.stderr)

    tag = f"{ROW_LABEL[row]} · {SF_LABEL[sf]} · Base {baseline:.0f} ns" \
        if baseline is not None else f"{ROW_LABEL[row]} · {SF_LABEL[sf]}"
    if ctl:
        tag += " · RRQ"
    if demo:
        ax.text(0.5, 0.5, DEMO_WATERMARK, transform=ax.transAxes, fontsize=FS_ANNOT,
                color="#d03b3b", ha="center", va="center", rotation=12, alpha=0.8, zorder=7)

    frame_axes(ax)
    # Two boxes, two jobs: the panel tag and the key. [C85]
    tag_leg = ax.legend(handles=[], loc="upper left", ncol=1, title=tag,
                        **dict(LEGEND_KW_TIGHT, handlelength=1.6))
    tag_leg.get_title().set_fontsize(FS_ANNOT)
    tag_leg.get_title().set_color(INK)
    tag_leg._legend_box.align = "left"
    tag_leg.set_zorder(10)
    boxes = [tag_leg]           # what an end label must not be drawn under
    if key:
        handles, labels = key
        ax.add_artist(tag_leg)      # a second ax.legend() would replace it
        # HandlerTuple(ndivide=1) overlays the two artists of a `victim?` entry. [C86]
        key_leg = ax.legend(handles=handles, labels=labels, loc="upper right",
                            ncol=1, handler_map={tuple: HandlerTuple(ndivide=1)},
                            **dict(LEGEND_KW_TIGHT, handlelength=1.6))
        key_leg._legend_box.align = "left"
        key_leg.set_zorder(10)
        boxes.append(key_leg)
    # The caller places the end labels (they need the whole figure). [C87]
    return ends, boxes


def draw_panel(rows, row, sf, *, iqr, demo, out_dir, ctl=False, quick=False,
               key=None, ylim=None):
    fig, ax = new_figure("full")
    fig.subplots_adjust(top=1 - TOP_PAD_IN / fig.get_figheight(), right=0.985)
    draw_panel_axes(rows, row, sf, ax=ax, iqr=iqr, demo=demo, ctl=ctl,
                    key=key, ylim=ylim)
    fit_left_margin(fig, ax)
    fit_bottom_margin(fig, ax)

    stem = stem_for(f"{row}_{sf}", ctl=ctl, quick=quick) + ("_iqr" if iqr else "")
    # ds §7.5: the quick campaign is not a paper figure, so it does not enter
    # sub_fig/ -- it lands beside the preview sheet, prefixed, and stops there.
    rel_dir = "" if quick else os.path.join(SUBFIG_DIR, sf)
    panel_dir = os.path.join(out_dir, rel_dir)
    os.makedirs(panel_dir, exist_ok=True)
    fig.savefig(os.path.join(panel_dir, stem + ".pdf"))
    fig.savefig(os.path.join(panel_dir, stem + ".png"), dpi=300)
    # The control's title replaces the figure-A wording. [C88]
    title = (f"ldir_sf_busy — {ROW_LABEL[row]} probe, {sf} xsock control" if ctl
             else f"ldir_sf_busy — {ROW_LABEL[row]} probe under {sf} pressure")
    save_annotated(fig, ax, os.path.join(panel_dir, stem + "_annotated.png"),
                   title=title, note=annot_note(ctl=ctl, iqr=iqr))
    plt.close(fig)
    return os.path.join(rel_dir, stem)


def draw_preview(rows, *, iqr, demo, out_dir, ctl=False, quick=False,
                 end_labels=True, name=None):
    """A visual contact sheet of the main 12 panels: rows are probe classes
    and columns are lookup/alloc.  For quick inspection, not the paper. [C89]
    """
    fig, axes = plt.subplots(len(ROWS), len(SFS), figsize=(6.67, 7.80),
                             sharex=False, sharey=False)
    fig.subplots_adjust(left=0.055, right=0.995, bottom=0.035, top=0.995,
                        wspace=0.12, hspace=0.18)
    key = legend_key_handles(rows, ctl=ctl)
    panels = []
    for r, row in enumerate(ROWS):
        for c, sf in enumerate(SFS):
            ends, boxes = draw_panel_axes(
                rows, row, sf, ax=axes[r][c], iqr=iqr, demo=demo, ctl=ctl,
                key=(key if (row, sf) == KEY_PANEL else None))
            panels.append((axes[r][c], ends, boxes))
    if end_labels:
        place_end_labels(fig, panels)
    stem = stem_for(name or "preview", ctl=ctl, quick=quick) + ("_iqr" if iqr else "")
    os.makedirs(out_dir, exist_ok=True)
    fig.savefig(os.path.join(out_dir, stem + ".pdf"))
    fig.savefig(os.path.join(out_dir, stem + ".png"), dpi=300)
    plt.close(fig)
    return stem


# ------------------------------------------------------------- merged panels
def _report_key_width(ax, leg, pid, sf, n, entries=None):
    """The key's box, in inches and as a fraction of the plot box. [C90]"""
    fig = ax.figure
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    bb = leg.get_window_extent(rend)
    ab = ax.get_window_extent(rend)
    print("[keyw] %s/%s: %d curves in %d entries, key %.2f x %.2f in = "
          "%.0f%% x %.0f%% of the plot box"
          % (pid, sf, n, n if entries is None else entries,
             bb.width / fig.dpi, bb.height / fig.dpi,
             100.0 * bb.width / ab.width, 100.0 * bb.height / ab.height),
          file=sys.stderr)


def _pair_key_entries(curves, *, drop_row=False, drop_rel=False):
    """(handles, labels) for one panel's key, in drawing order: one entry per
    curve by default, or collapsed to the channels the panel introduces. [C91]
    """
    def handle(c):
        return Line2D([], [], color=c["color"], ls=c["ls"], lw=c["lw"],
                      alpha=c["alpha"], marker=c["marker"], ms=MS, mew=MEW,
                      mfc=c["color"], mec=c["color"])

    row_of = lambda c: PAIR_ROW_LABEL.get(c["row"], ROW_LABEL[c["row"]])
    owner_of = lambda c: PAIR_OWNER_SHORT.get(c["owner"], c["owner"])
    rel_of = lambda c: PAIR_REL_SHORT.get(c["rel"], c["rel"])

    if not PAIR_KEY_COLLAPSE:
        # drop_row leaves out the first field (per-row preview only). [C92]
        keep = curves
        if drop_rel:
            order, by = [], {}
            for c in curves:
                k = (c["row"], c["owner"])
                if k not in by:
                    order.append(k)
                    by[k] = []
                by[k].append(c)
            keep = [next((m for m in by[k] if m["rel"] == "same"), by[k][0])
                    for k in order]
        fields = (((owner_of(c),) if drop_rel else (owner_of(c), rel_of(c)))
                  if drop_row
                  else ((row_of(c), owner_of(c)) if drop_rel
                        else (row_of(c), owner_of(c), rel_of(c)))
                  for c in keep)
        return ([handle(c) for c in keep],
                [PAIR_FIELD_SEP.join(f) for f in fields])

    # the SOLID member of each (row, owner) pair: it is the measurement, and
    # its dash pattern is the one the reader has to be able to match.
    order, by = [], {}
    for c in curves:
        k = (c["row"], c["owner"])
        if k not in by:
            order.append(k)
            by[k] = []
        by[k].append(c)
    reps = [next((m for m in by[k] if m["rel"] == "same"), by[k][0])
            for k in order]

    key_of = owner_of if len({owner_of(c) for c in reps}) > 1 else row_of
    groups, seen = [], {}
    for c in reps:
        lab = key_of(c)
        if lab in seen:
            groups[seen[lab]][1].append(c)
        else:
            seen[lab] = len(groups)
            groups.append((lab, [c]))
    handles = [handle(members[0]) if len(members) == 1
               else tuple(handle(m) for m in members)
               for _lab, members in groups]
    return handles, [lab for lab, _members in groups]


def draw_pair_axes(rows, pair, sf, *, ax, iqr, demo, ctl=False, pinned=True,
                   legend_loc=None):
    """One MERGED panel: the two probe rows of `pair`, one press_sf, one y axis. [C93]"""
    pid, probe_rows = pair
    slot_of = {r: PAIR_ROW_SLOT[r] for r in probe_rows}
    ax.set_label("%s/%s" % (pid, sf))          # _report_boxes names the panel
    drawn, ends, baselines, curves = plot_lines(
        ax, rows, probe_rows, sf, ctl=ctl, iqr=iqr, marker_of=PAIR_MARKER,
        color_of=lambda row, owner, rel, release:
            pair_curve_color(slot_of[row], owner, rel))
    if pinned:
        top, ticks = PAIR_YLIM[(pid, sf)]
        lo = -PAIR_Y_GUTTER * top
    else:
        ticks = None                       # MaxNLocator, see below
        top = _nice_top(max(drawn) * Y_HEADROOM) if drawn else Y_FIXED[1]
        lo = min(0.0, min(drawn) if drawn else 0.0) - PAIR_Y_GUTTER * top

    ax.set_xlim(*X_FIXED)
    if PAIR_XTICKS is None:
        ax.xaxis.set_major_locator(MaxNLocator(nbins=5, integer=True))
    else:
        ax.set_xticks(PAIR_XTICKS)
    ax.set_ylim(lo, top)
    if ticks is not None:
        ax.set_yticks(ticks)
    else:
        locator = MaxNLocator(nbins=4)
        auto_ticks = [t for t in locator.tick_values(lo, top)
                      if lo <= t < top]
        ax.set_yticks(auto_ticks)

    # Say on stderr what left the box. [C94]
    if pinned:
        above = [y for y in drawn if y > top]
        if above:
            print("[y over] %s/%s: %d point(s) ABOVE the top %.0f, max %.0f ns "
                  "-- raise PAIR_YLIM, the max must be in the box"
                  % (pid, sf, len(above), top, max(above)), file=sys.stderr)
        below = [y for y in drawn if y < lo]
        if below:
            print("[y clip] %s/%s: %d point(s) BELOW the bottom %.1f, min %.1f "
                  "ns -- widen PAIR_YLIM" % (pid, sf, len(below), lo, min(below)),
                  file=sys.stderr)

    # `ends` is discarded: no numbers on the sheet. [C95]
    del ends

    if demo:
        ax.text(0.5, 0.5, DEMO_WATERMARK, transform=ax.transAxes, fontsize=FS_ANNOT,
                color="#d03b3b", ha="center", va="center", rotation=12, alpha=0.8, zorder=7)

    # Every panel names its own axes. [C96]
    ax.set_xlabel(PAIR_XLABEL, fontsize=PAIR_FS_X_AXIS, labelpad=ps.D_LABEL_PAD)
    ax.set_ylabel(PAIR_YLABEL, fontsize=PAIR_FS_Y_AXIS, labelpad=ps.D_LABEL_PAD)
    frame_axes(ax)

    # The panel's own key, one entry per curve, in drawing order. [C97]
    handles, labels = _pair_key_entries(curves)
    leg = ax.legend(handles=handles, labels=labels,
                    ncol=PAIR_LEGEND_NCOL.get((pid, sf), 1),
                    loc=(legend_loc or
                         PAIR_LEGEND_LOC.get((pid, sf), "upper right")),
                    handler_map=PAIR_KEY_HANDLER,
                    # Key packing squeezed (2026-08-27). [C98]
                    **dict(LEGEND_KW_TIGHT, fontsize=PAIR_FS_LEGEND,
                           **PAIR_KEY_PACK))
    leg._legend_box.align = "left"
    leg.set_zorder(10)
    FRAME_LEGEND(leg)
    boxes = [leg]
    _report_key_width(ax, leg, pid, sf, len(curves), entries=len(labels))
    return boxes, curves


# Canvas: one panel = one host_ws_knee box. [C99]
PAIR_BOX = (5.40, 2.86)             # one panel's plot box, inches
# PAIR_SHEET_GUESS: first-draw size only. [C100]
PAIR_SHEET_GUESS = (13.0, 7.2)
PAIR_GAP_IN = 0.098                 # 2.5 mm, the seam between cells
# PAIR_PAD_IN: canvas edge -> outermost ink. [C101]
PAIR_PAD_IN = 0.03
# PAIR_OUT_R_IN: right pad (sheet titles removed). [C102]
PAIR_OUT_R_IN = 0.06
# PAIR_TOP_IN: cell top -> top spine. [C103]
PAIR_TOP_IN = 0.04
# First-pass margin guesses only; _fit_cell_margins() replaces them. [C104]
PAIR_MARGIN_GUESS = dict(L=0.80, R=0.22, B=0.35)

# Axis titles, per panel. [C105]
PAIR_YLABEL = "Added Latency (ns)"
PAIR_XLABEL = "Achieved BW (GB/s)"
# The per-curve key's type size and packing on the design canvas. [C106]
PAIR_FS_LEGEND = ps.FS_D_LEGEND
# Axis-title sizes as globals (one panel, two canvases). [C107]
PAIR_FS_X_AXIS = ps.FS_D_X_AXIS
PAIR_FS_Y_AXIS = ps.FS_D_Y_AXIS
# PAIR_KEY_COLLAPSE: at most two key entries (half-column files). [C108]
PAIR_KEY_COLLAPSE = False
# Key handle drawing and packing, as globals. [C109]
PAIR_KEY_HANDLER = {tuple: HandlerTuple(ndivide=1)}
PAIR_KEY_PACK = dict(handlelength=1.0, handletextpad=0.2, borderpad=0.15)
#: key columns, per (pair id, press_sf).  1 unless a panel is MEASURED to need
#: two.  Empty = every panel is one column.
PAIR_LEGEND_NCOL = {}
# PAIR_XTICKS: the half-column files' x ticks. [C110]
PAIR_XTICKS = None
# No sheet-level text at all. [C111]


def _sheet_margins():
    """(left, bottom, top) in inches.  All three are one PAIR_PAD_IN. [C112]"""
    return PAIR_PAD_IN, PAIR_PAD_IN, PAIR_PAD_IN


def sheet_layout(nrow, ol, ob, ot, L, R, B, T, ncol=len(SFS)):
    """The whole sheet geometry, in inches, from the measured margins. [C113]"""
    cw = [l + PAIR_BOX[0] + R for l in L]
    ch = PAIR_BOX[1] + B + T
    x, acc = [], ol
    for c in range(ncol):
        x.append(acc + L[c])
        acc += cw[c] + PAIR_GAP_IN
    return dict(W=ol + sum(cw) + (ncol - 1) * PAIR_GAP_IN + PAIR_OUT_R_IN,
                H=ob + nrow * ch + (nrow - 1) * PAIR_GAP_IN + ot,
                ol=ol, ob=ob, ot=ot, x=x, ch=ch, B=B)


def _cell_rect(lay, r, c, nrow):
    """The PLOT BOX of cell (r, c), in figure fractions. [C114]"""
    y0 = lay["ob"] + (nrow - 1 - r) * (lay["ch"] + PAIR_GAP_IN) + lay["B"]
    return [lay["x"][c] / lay["W"], y0 / lay["H"],
            PAIR_BOX[0] / lay["W"], PAIR_BOX[1] / lay["H"]]


def _fit_cell_margins(fig, axes, pad_in=PAIR_PAD_IN):
    """([left per column], right, bottom) in inches, MEASURED from the labels. [C115]"""
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    dpi = fig.dpi
    ncol = len(axes[0])
    left = [0.0] * ncol
    right = bottom = 0.0
    for row in axes:
        for c, ax in enumerate(row):
            box = ax.get_window_extent(rend)
            ylab = [t for t in ax.get_yticklabels() if t.get_text()]
            if ylab:
                left[c] = max(left[c], (box.x0 - min(t.get_window_extent(rend).x0
                                                     for t in ylab)) / dpi)
            if ax.yaxis.label.get_text():
                left[c] = max(left[c], (box.x0
                                        - ax.yaxis.label.get_window_extent(rend).x0) / dpi)
            xlab = [t for t in ax.get_xticklabels() if t.get_text()]
            if xlab:
                bottom = max(bottom, (box.y0 - min(t.get_window_extent(rend).y0
                                                   for t in xlab)) / dpi)
                right = max(right, (max(t.get_window_extent(rend).x1
                                        for t in xlab) - box.x1) / dpi)
            if ax.xaxis.label.get_text():
                bottom = max(bottom, (box.y0
                                      - ax.xaxis.label.get_window_extent(rend).y0) / dpi)
    return ([l + pad_in for l in left], max(right, 0.0) + pad_in,
            bottom + pad_in)


# The design-canvas style swap: helpers read module globals. [C116]
D_SCALE = ps.D_DATA_LW / LW_MAIN


def _identity_legend(leg):
    return leg


FRAME_LEGEND = _identity_legend      # LEGEND_KW already styles the print box

_DESIGN_STYLE = dict(
    MS=ps.D_MARKER_SIZE, MEW=ps.D_MARKER_EDGE_LW,
    LW_MAIN=ps.D_DATA_LW, LW_THIN=0.7 * ps.D_DATA_LW,
    IQR_LW=IQR_LW * D_SCALE, IQR_CAP=IQR_CAP * D_SCALE,
    SPINE_LW=ps.D_SPINE_LW,
    FS_TICK=ps.FS_D_TICK, FS_AXIS=ps.FS_D_X_AXIS,
    # the tag box's TITLE, which in print mode is the same size as its entries
    # (FS_ANNOT == FS_LEGEND == 6.5); the design family's legend size is 22.
    FS_ANNOT=ps.FS_D_LEGEND,
    # the end deltas are in-plot VALUE labels, so they take the size the four
    # path1 figures write bar values and curve names at, not the footnote size
    FS_END=ps.FS_D_INPLOT,
    REL_STYLE=_rel_style(D_SCALE),
    RELEASE_LS={k: _dash(v, D_SCALE) for k, v in RELEASE_LS.items()},
    STITCH_LS=_dash(STITCH_LS, D_SCALE),
    PRED_LS=_dash(PRED_LS, D_SCALE),
    END_HALO_PT=END_HALO_PT * D_SCALE,
    END_OFFSETS=tuple((dx * D_SCALE, dy * D_SCALE, ha, va)
                      for dx, dy, ha, va in END_OFFSETS),
    END_MARKER_KEEP_PT=ps.D_MARKER_SIZE / 2.0 + 1.2 * D_SCALE,
    frame_axes=ps.frame_axes_design,
    FRAME_LEGEND=ps.frame_legend_design,
    # Legend packing tighter than the print box. [C117]
    LEGEND_KW_TIGHT=dict(LEGEND_KW_TIGHT, labelspacing=0.10, borderpad=0.16,
                         borderaxespad=0.30, handletextpad=0.3,
                         columnspacing=0.6),
)


@contextlib.contextmanager
def swap_globals(**kw):
    """Rebind module globals for the duration, then put them back. [C118]"""
    saved = {k: globals()[k] for k in kw}
    globals().update(kw)
    try:
        yield
    finally:
        globals().update(saved)


@contextlib.contextmanager
def design_style():
    """Draw at DESIGN-canvas type and ink for the duration. [C119]"""
    apply_design_rc()
    try:
        with swap_globals(**_DESIGN_STYLE):
            yield
    finally:
        apply_paper_rc()


def _seg_hits_rect(x0, y0, x1, y1, bb):
    """Liang-Barsky: does the segment (x0,y0)-(x1,y1) meet the rect `bb`? [C120]"""
    xlo, xhi, ylo, yhi = bb
    if x0 != x0 or y0 != y0 or x1 != x1 or y1 != y1:     # NaN = a broken line
        return False
    dx, dy = x1 - x0, y1 - y0
    t0, t1 = 0.0, 1.0
    for p, q in ((-dx, x0 - xlo), (dx, xhi - x0),
                 (-dy, y0 - ylo), (dy, yhi - y0)):
        if p == 0:
            if q < 0:
                return False
            continue
        r = q / p
        if p < 0:
            if r > t1:
                return False
            t0 = max(t0, r)
        else:
            if r < t0:
                return False
            t1 = min(t1, r)
    return t0 <= t1


def _rect_gap(x, y, bb):
    """Distance from the point (x, y) to the rect `bb`, in axes fractions (0 inside). [C121]"""
    xlo, xhi, ylo, yhi = bb
    dx = max(xlo - x, 0.0, x - xhi)
    dy = max(ylo - y, 0.0, y - yhi)
    return (dx * dx + dy * dy) ** 0.5


def _report_boxes(fig, panels):
    """Say, on stderr, what every legend box in the sheet covers. [C122]"""
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    for ax, _ends, boxes in panels:
        ab = ax.get_window_extent(rend)
        if ab.width <= 0 or ab.height <= 0:
            continue
        xlo, xhi = ax.get_xlim()
        ylo, yhi = ax.get_ylim()
        bbs = []
        for b in boxes:
            bb = b.get_window_extent(rend)
            bbs.append(((bb.x0 - ab.x0) / ab.width, (bb.x1 - ab.x0) / ab.width,
                        (bb.y0 - ab.y0) / ab.height, (bb.y1 - ab.y0) / ab.height))
        for i in range(len(bbs)):
            for j in range(i + 1, len(bbs)):
                a1, a2 = bbs[i], bbs[j]
                if (min(a1[1], a2[1]) - max(a1[0], a2[0]) > 0
                        and min(a1[3], a2[3]) - max(a1[2], a2[2]) > 0):
                    print("[box] %s: two legend boxes OVERLAP -- %s and %s"
                          % (ax.get_label() or "panel", a1, a2), file=sys.stderr)
        gap = float("inf")
        for ln in ax.get_lines():
            xd, yd = ln.get_xdata(), ln.get_ydata()
            if len(xd) == 0:
                continue
            fs = [((x - xlo) / (xhi - xlo), (y - ylo) / (yhi - ylo))
                  for x, y in zip(xd, yd)]
            hit = None
            for fx, fy in fs:
                for bb in bbs:
                    if bb[0] <= fx <= bb[1] and bb[2] <= fy <= bb[3]:
                        hit = ("a drawn point", fx, fy)
                        break
                if hit:
                    break
            if hit is None:
                for (x0, y0), (x1, y1) in zip(fs, fs[1:]):
                    for bb in bbs:
                        if _seg_hits_rect(x0, y0, x1, y1, bb):
                            hit = ("a line SEGMENT", 0.5 * (x0 + x1),
                                   0.5 * (y0 + y1))
                            break
                    if hit:
                        break
            if hit:
                print("[box] %s: a legend box COVERS %s at (%.3f, %.3f)"
                      % (ax.get_label() or "?", hit[0], hit[1], hit[2]),
                      file=sys.stderr)
            # Clearance: sample every segment finely. [C123]
            for k, (fx, fy) in enumerate(fs):
                if fx != fx or fy != fy:
                    continue
                for bb in bbs:
                    gap = min(gap, _rect_gap(fx, fy, bb))
                if k + 1 < len(fs):
                    gx, gy = fs[k + 1]
                    if gx != gx or gy != gy:
                        continue
                    for t in range(1, 20):
                        mx = fx + (gx - fx) * t / 20.0
                        my = fy + (gy - fy) * t / 20.0
                        for bb in bbs:
                            gap = min(gap, _rect_gap(mx, my, bb))
        if bbs and gap < float("inf"):
            print("[gap] %s: closest ink to a legend box %.1f %% of the panel"
                  % (ax.get_label() or "?", 100.0 * gap), file=sys.stderr)
        # No end label may lie on a curve. [C124]
        ink = _curve_ink(ax)
        pad = END_HALO_PT * fig.dpi / 72.0
        for t in ax.texts:
            bb = t.get_window_extent(rend).padded(pad)
            cov = sum(_seg_len_in_box(p0, p1, bb) * w for p0, p1, w in ink)
            if cov > 1.0:
                print("[end] %s: label %r lies on %.0f px^2 of curve ink"
                      % (ax.get_label() or "?", t.get_text(), cov),
                      file=sys.stderr)


# What sfb_preview_points.csv carries, in order. [C125]
POINTS_CSV = "sfb_preview_points.csv"
POINTS_COLS = [
    # who
    ("panel", None), ("curve", None), ("color", None),
    ("row", None), ("press_sf", None), ("victim_owner", None),
    ("cha_rel", None), ("press_release", None),
    # the point, as drawn
    ("rung", None), ("bw_gb_s", None), ("p50_ns", None), ("delta_ns", None),
    # EMPTY on every ordinary curve; the lender's cha_rel when this curve's
    # own rung 0 was gated away and borrow_rung0() supplied one.
    ("base_ns", None), ("base_from", None), ("p25_ns", None), ("p75_ns", None),
    ("n_samples", None), ("g1", None),
    # The TOR residency witness columns. [C126]
    ("tor_res_ns", None), ("tor_res_delta_ns", None),
    # CHA X -- the probe's own home CHA, which the pressure is aimed at
    ("chaX_ins_per_s", "chaX_ins_per_s"),
    ("chaX_occ_per_ins", "chaX_occ_per_ins"),
    ("chaX_rej_per_ins", "chaX_rej_per_ins"),
    # CHA X, requester-side (TOR_INSERTS.IA / TOR_OCCUPANCY.IA)
    ("chaXreq_ins_per_s", "chaXreq_ins_per_s"),
    ("chaXreq_occ_per_ins", "chaXreq_occ_per_ins"),
    ("chaXreq_rej_per_ins", "chaXreq_rej_per_ins"),
    # CHA Y -- the control CHA the `diff` line aims at
    ("chaY_ins_per_s", "chaY_ins_per_s"),
    # what the snoop filter did
    ("sf_evict_per_s", "sf_evict_per_s"), ("sf_hit_per_ins", "sf_hit_per_ins"),
    ("dir_lookup_per_ins", "dir_lookup_per_ins"),
    ("dir_update_per_ins", "dir_update_per_ins"),
    ("rej_sf_victim_per_ins", "rej_sf_victim_per_ins"),
    # memory, and the device generator
    ("imc_cas_rd_per_op", "imc_cas_rd_per_op"),
    ("dev_ops_per_s", "dev_ops_per_s"),
    # provenance
    ("press_ncpu", "press_ncpu"), ("press_hint", "press_hint"),
    ("arena_lines", "arena_lines"), ("ring_lines", "ring_lines"),
    ("run_ids", "run_ids"),
]


def _num(v, nd):
    """A measured value at a stated precision, or "" -- never a 0 standing in
    for a column the run did not write."""
    if v is None or v == "":
        return ""
    try:
        return ("%%.%df" % nd) % float(v)
    except (TypeError, ValueError):
        return str(v)


def write_point_table(drawn_curves, path):
    """Every point of the merged 2x2, one row each, with its counters. [C127]"""
    n = 0
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow([c for c, _ in POINTS_COLS])
        for (pid, sf), curves in drawn_curves:
            for c in curves:
                label = PAIR_FIELD_SEP.join((
                    PAIR_ROW_LABEL.get(c["row"], ROW_LABEL[c["row"]]),
                    PAIR_OWNER_SHORT.get(c["owner"], c["owner"]),
                    PAIR_REL_SHORT.get(c["rel"], c["rel"])))
                res = c.get("res_ns") or [None] * len(c["pts"])
                for pt, x, y, rv in zip(c["pts"], c["xs"], c["ys"], res):
                    raw = pt.get("raw", {})
                    abs_res = tor_res_ns(pt)
                    vals = dict(
                        panel="%s/%s" % (pid, sf), curve=label, color=c["color"],
                        row=c["row"], press_sf=sf, victim_owner=c["owner"],
                        cha_rel=c["rel"], press_release=c["release"],
                        rung=pt["rung"], bw_gb_s=_num(x, 4),
                        p50_ns=_num(pt["p50"], 2), delta_ns=_num(y, 2),
                        base_ns=_num(c["base"], 2),
                        base_from=c.get("base_from", ""),
                        p25_ns=_num(pt["p25"], 2), p75_ns=_num(pt["p75"], 2),
                        n_samples=(pt["n"] if pt["n"] is not None else ""),
                        g1=_num(pt["g1"], 4),
                        tor_res_ns=_num(abs_res, 2),
                        tor_res_delta_ns=_num(rv, 2))
                    w.writerow([vals[col] if src is None else raw.get(src, "")
                                for col, src in POINTS_COLS])
                    n += 1
    print("[points] %s: %d points, %d curves, %d columns"
          % (os.path.basename(path), n,
             sum(len(cs) for _, cs in drawn_curves), len(POINTS_COLS)),
          file=sys.stderr)
    return n


def draw_preview_pairs(rows, *, iqr, demo, out_dir, ctl=False, quick=False,
                       mixture=None):
    """The merged 2x2: rows are the PAIRS, columns are lookup/alloc. [C128]"""
    iqr = iqr or SHIPPED_SPREAD        # this sheet always carries its bars
    nrow = len(PAIRS) + (1 if mixture else 0)
    with design_style(), swap_globals(PLAIN_RELEASES=PAIR_PLAIN_RELEASE):
        fig = plt.figure(figsize=PAIR_SHEET_GUESS)
        outer = _sheet_margins()
        m = dict(PAIR_MARGIN_GUESS)
        lay = sheet_layout(nrow, *outer, [m["L"]] * len(SFS), m["R"], m["B"],
                           PAIR_TOP_IN)
        fig.set_size_inches(lay["W"], lay["H"])
        axes = [[fig.add_axes(_cell_rect(lay, r, c, nrow))
                 for c in range(len(SFS))] for r in range(nrow)]
        # ONE FILTERED ROW SET FOR THE WHOLE SHEET, so the curves and the key
        # cannot disagree about what is on it
        rows = [r for r in rows
                if (r["row"], r["sf"], r["owner"], r["rel"], r["release"])
                not in PAIR_DROP_LINES]
        # No sheet-level key: every panel builds its own. [C129]
        panels, drawn_curves = [], []
        for r, pair in enumerate(PAIRS):
            for c, sf in enumerate(SFS):
                boxes, curves = draw_pair_axes(
                    rows, pair, sf, ax=axes[r][c], iqr=iqr, demo=demo, ctl=ctl,
                    pinned=not quick)
                panels.append((axes[r][c], [], boxes))
                drawn_curves.append(((pair[0], sf), curves))
        if mixture:
            ax_lat, ax_ev = axes[len(PAIRS)][0], axes[len(PAIRS)][1]
            b1, b2 = draw_mixture_axes(mixture, ax_lat=ax_lat, ax_ev=ax_ev,
                                       iqr=iqr)
            panels.append((ax_lat, [], b1))
            panels.append((ax_ev, [], b2))
        # Margin fit passes (moving an axes moves its labels). [C130]
        for npass in (1, 2, 3):
            L, R, B = _fit_cell_margins(fig, axes)
            lay = sheet_layout(nrow, *outer, L, R, B, PAIR_TOP_IN)
            fig.set_size_inches(lay["W"], lay["H"])
            for r in range(nrow):
                for c in range(len(SFS)):
                    axes[r][c].set_position(_cell_rect(lay, r, c, nrow))
            print("[margin] pass %d: canvas %.3f x %.3f in; box %.3f x %.3f; "
                  "in-cell left %s right %.3f bottom %.3f top %.3f; sheet "
                  "left %.3f bottom %.3f top %.3f right %.3f in"
                  % (npass, lay["W"], lay["H"], PAIR_BOX[0], PAIR_BOX[1],
                     " ".join("%.3f" % v for v in L), R, B, PAIR_TOP_IN,
                     lay["ol"], lay["ob"], lay["ot"], PAIR_OUT_R_IN),
                  file=sys.stderr)
        # No end labels on this sheet. [C131]
        if mixture:
            # after every legend and label exists: the marks sit on the spines
            fig.canvas.draw()
            _corner_zero(fig, ax_lat, x_break=MIX_XTICKS[0])
            _corner_zero(fig, ax_ev, x_break=MIX_XTICKS[0],
                         y_break_log=(MIX_YLIM_EV[0], MIX_YLIM_EV[1],
                                      MIX_EV_TICKS[0]))
        _report_boxes(fig, panels)
        over = ps.ink_overflow(fig)
        if over:
            print("[ink] %d text(s) leave the canvas: %s"
                  % (len(over), over[:4]), file=sys.stderr)
        # One sheet, one name (no _iqr stem). [C132]
        stem = stem_for("preview", ctl=ctl, quick=quick)
        os.makedirs(out_dir, exist_ok=True)
        # The point table is written once, beside the sheet. [C133]
        if not (demo or quick or ctl or mixture):
            write_point_table(drawn_curves, os.path.join(out_dir, POINTS_CSV))
        fig.savefig(os.path.join(out_dir, stem + ".pdf"))
        fig.savefig(os.path.join(out_dir, stem + ".png"), dpi=300)
        plt.close(fig)
    return stem


# The four merged panels written as four files (sfb_4_figs/). [C134]
PAIR_PANEL_DIR = "sfb_4_figs"
# The file stem of each panel. [C135]
PAIR_PANEL_STEM = {("C", "lookup"): "host_lookup",
                   ("C", "alloc"):  "host_alloc",
                   ("D", "lookup"): "dev_lookup",
                   ("D", "alloc"):  "dev_alloc"}
# The design-canvas swap (almost empty on purpose). [C136]
_PANEL_STYLE_DESIGN = dict(PLAIN_RELEASES=PAIR_PLAIN_RELEASE)
# The half-column style swap. [C137]
_PANEL_STYLE = dict(PAIR_FS_X_AXIS=ps.FS_AXIS, PAIR_FS_Y_AXIS=ps.FS_AXIS,
                    PAIR_FS_LEGEND=ps.FS_LEGEND,
                    PAIR_KEY_COLLAPSE=True,
                    PAIR_XTICKS=[0, 5, 10, 15],
                    # Grouped key entries draw two lines in one handle. [C138]
                    PAIR_KEY_HANDLER={tuple: HandlerTuple(ndivide=None, pad=0.4)},
                    PAIR_KEY_PACK=dict(handlelength=1.8, handletextpad=0.25,
                                       borderpad=0.2),
                    # D/alloc key moves out of `lower right` on this canvas. [C139]
                    PAIR_LEGEND_LOC={**PAIR_LEGEND_LOC,
                                     ("D", "alloc"): "upper left"},
                    PLAIN_RELEASES=PAIR_PLAIN_RELEASE)


def draw_pair_panel_files(rows, *, iqr, demo, out_dir, ctl=False, quick=False,
                          canvas="design"):
    """The four merged panels, one PDF each, in PAIR_PANEL_DIR. [C140]"""
    design = canvas == "design"
    W, H = ((ps.FIG_W_DESIGN, ps.FIG_H_PAIR) if design
            else (ps.FIG_W_IN, ps.FIG_H_IN))
    # Fit pads follow the canvas. [C141]
    pad_in = PAIR_PAD_IN if design else ps.LEFT_PAD_IN
    top_in = PAIR_PAD_IN if design else ps.TOP_PAD_IN
    panel_dir = os.path.join(out_dir, PAIR_PANEL_DIR)
    os.makedirs(panel_dir, exist_ok=True)
    made = []
    if not design:
        apply_paper_rc()      # print rc, and BEFORE any Figure exists
    style = _PANEL_STYLE_DESIGN if design else _PANEL_STYLE
    with (design_style() if design else contextlib.nullcontext()), \
            swap_globals(**style):
        # THE SAME FILTERED ROW SET AS THE SHEET, so a panel file and the cell
        # it replaces cannot draw different curves.
        rows = [r for r in rows
                if (r["row"], r["sf"], r["owner"], r["rel"], r["release"])
                not in PAIR_DROP_LINES]
        figs = []
        for pair in PAIRS:
            for sf in SFS:
                fig = plt.figure(figsize=(W, H))
                #: first-draw rect only; the fit loop below replaces it.
                ax = fig.add_axes([0.22, 0.24, 0.76, 0.72])
                boxes, _curves = draw_pair_axes(rows, pair, sf, ax=ax, iqr=iqr,
                                                demo=demo, ctl=ctl,
                                                pinned=not quick)
                figs.append(((pair[0], sf), fig, ax, boxes))
        # Three margin passes. [C142]
        for npass in (1, 2, 3):
            L = R = B = 0.0
            for _pid, fig, ax, _boxes in figs:
                l, r, b = _fit_cell_margins(fig, [[ax]], pad_in=pad_in)
                L, R, B = max(L, l[0]), max(R, r), max(B, b)
            for _pid, fig, ax, _boxes in figs:
                ax.set_position([L / W, B / H,
                                 (W - L - R) / W, (H - B - top_in) / H])
            print("[panel] pass %d: %s canvas %.3f x %.3f in; box %.3f x %.3f; "
                  "left %.3f right %.3f bottom %.3f top %.3f in"
                  % (npass, canvas, W, H, W - L - R, H - B - top_in, L, R, B,
                     top_in), file=sys.stderr)
        for (pid, sf), fig, ax, boxes in figs:
            _report_boxes(fig, [(ax, [], boxes)])
            over = ps.ink_overflow(fig)
            if over:
                print("[ink] %s/%s: %d text(s) leave the canvas: %s"
                      % (pid, sf, len(over), over[:4]), file=sys.stderr)
            stem = (stem_for(PAIR_PANEL_STEM[(pid, sf)], ctl=ctl, quick=quick)
                    + ("_iqr" if iqr else ""))
            #: PDF ONLY -- see PAIR_PANEL_DIR.  This call used to write a
            #: 600 dpi PNG beside it.
            fig.savefig(os.path.join(panel_dir, stem + ".pdf"))
            plt.close(fig)
            made.append(os.path.join(PAIR_PANEL_DIR, stem))
    return made


# Paper Figure 5: two merged panels per coherence path. [C144]
PAPER_PATH_PANEL_DIR = "sfb_4_figs"
PAPER_PATH_ROWS = {
    "1": ("intraC", "interD_c"),
    "3": ("interC", "interCD_c"),
}
PAPER_PATH_STEM = {
    ("1", "lookup"): "sfb_path1_lookup",
    ("1", "alloc"): "sfb_path1_alloc",
    ("3", "lookup"): "sfb_path3_lookup",
    ("3", "alloc"): "sfb_path3_alloc",
}
PAPER_PATH_MARKER = {
    "intraC": "o", "interD_c": "x",
    "interC": "o", "interCD_c": "x",
}
# The design canvas for the paper path panels. [C145]
PAPER_PATH_W = ps.FIG_W_DESIGN
PAPER_PATH_H = ps.FIG_H_PAIR
# Author update: Path 1 panels are one third shorter and show host pressure only.
PAPER_PATH1_H = PAPER_PATH_H * 2 / 3
# Top headroom: the frame sits above the last tick. [C146]
PAPER_PATH_YLIM = {"1": (-3.0, 95.0), "3": (-5.5, 31.5)}
PAPER_PATH_YTICKS = {"1": [0, 30, 60, 90], "3": [0, 10, 20, 30]}


PATH1_CURVE_COLORS = {
    ("intraC", "diff"): "#887447",
    ("intraC", "same"): "#236292",
    ("interD_c", "diff"): "#924239",
    ("interD_c", "same"): "#468f63",
}
PATH1_CURVE_MARKERS = {
    ("intraC", "diff"): "o",
    ("intraC", "same"): "s",
    ("interD_c", "diff"): "x",
    ("interD_c", "same"): "^",
}


# Path 1: key inside the box, per-panel y frames (2026-09-16). [C149]
PATH1_YFRAME = {"lookup": (115.0, [0, 30, 60, 90]),
                "alloc": (340.0, [0, 100, 200, 300])}
PATH1_KEY_NCOL = {"lookup": 1, "alloc": 1}
# Path 1 key handles drawn like the rsf_ws_bw_lat_b_p95 key. [C150]
PATH1_KEY_PACK = dict(ps.LEGEND_KW_TIGHT, handletextpad=0.15,
                      labelspacing=0.15, borderpad=0.15, borderaxespad=0.2)
PATH1_KEY_HANDLE_PT = 19.0
PATH1_KEY_MS = ps.D_MARKER_SIZE - 1.0
PATH1_KEY_LW = 1.1 * ps.D_DATA_LW
PATH1_KEY_X_MEW = 2.0


def _paper_path_lines(ax, rows, probe_rows, sf, *, iqr, witness=False,
                      witness_ax=None):
    """Draw one path's two probes with stable semantic visual channels."""
    rows = [r for r in rows
            if not (r["row"] in PAPER_PATH_ROWS["1"] and r["owner"] == "dev")]
    return plot_lines(
        ax, rows, probe_rows, sf, ctl=False, iqr=iqr, witness=witness,
        witness_ax=witness_ax,
        marker_of=lambda row, rel: PATH1_CURVE_MARKERS.get(
            (row, rel), PAPER_PATH_MARKER[row]),
        color_of=lambda row, owner, rel, release:
            PATH1_CURVE_COLORS.get((row, rel), OWNER_COLOR[owner]))


# The per-curve key's type size on these panels (history). [C151]
PAPER_PATH_FS_LEGEND = ps.FS_D_LEGEND

# The shipped panels size the key with the sizer (one size). [C152]
PAPER_PATH_FS_LEG_CEIL = ps.FS_D_LEGEND     # 20.0
PAPER_PATH_FS_LEG_STEP = 0.5
PAPER_PATH_LEG_NCOLS = (1, 2, 3)
PAPER_PATH_LEG_SPLIT_TOPS = [(nc, nc * rows)
                             for nc in (1, 2, 3) for rows in (1, 2, 3)]
# Legend corners to try, per panel. [C153]
PAPER_PATH_LEG_LOCS = ("upper left", "upper right", "lower right", "lower left")
#: Daylight the box must keep from the nearest ink, in DESIGN-canvas inches
#: (0.055 in = 4.0 design pt), the saturation family's floor.
PAPER_PATH_LEG_MIN_GAP_IN = 0.055
# A fixed handle length in points. [C154]
PAPER_PATH_LEG_HANDLE_PT = 2.0 * 13.0
# Which panels name the CHA relation as a channel. [C155]
PAPER_PATH_KEY_DROP_REL = {("1", "lookup"), ("1", "alloc")}


# How the witness lines are named in the key. [C156]
WITNESS_KEY_LABEL = "TOR residency"


def _paper_path_handles(curves, *, witness=False, drop_row=False,
                        drop_rel=False):
    """(handles, labels) for one panel's key, witness entry included."""
    if curves and all((c["row"], c["rel"]) in PATH1_CURVE_COLORS
                      and c["owner"] == "host" for c in curves):
        # Key handles drawn opaque, like the rsf_ws_bw_lat_b_p95 key. [C157]
        handles = [Line2D([], [], color=c["color"], ls=c["ls"],
                          lw=PATH1_KEY_LW, alpha=1.0, marker=c["marker"],
                          ms=PATH1_KEY_MS,
                          mew=(PATH1_KEY_X_MEW if c["marker"] == "x" else 0.0))
                   for c in curves]
        labels = [("interD" if c["row"] == "interD_c" else "intraC")
                  + "_" + c["rel"] for c in curves]
        for h, label in zip(handles, labels):
            h.set_label(label)
        return handles, labels
    handles, labels = _pair_key_entries(curves, drop_row=drop_row,
                                        drop_rel=drop_rel)
    if drop_rel:
        # The dash channel, named once. [C158]
        handles.append(Line2D([], [], color=INK, ls=REL_STYLE["diff"]["ls"],
                              lw=REL_STYLE["diff"]["lw"],
                              alpha=REL_STYLE["diff"]["alpha"]))
        labels.append(REL_LABEL["diff"])
    if witness and any(any(v is not None for v in c.get("res_ns", []))
                       for c in curves):
        handles.append(Line2D([], [], color=INK, ls=WITNESS_LS,
                              lw=LW_MAIN * WITNESS_LW_FRAC,
                              alpha=WITNESS_ALPHA))
        labels.append(WITNESS_KEY_LABEL)
    for h, lab in zip(handles, labels):
        h.set_label(lab)            # autosize_legend() builds from handles only
    return handles, labels


def _paper_path_autosize_legend(fig, ax, curves, *, witness=False,
                                drop_row=False, drop_rel=False,
                                locs=PAPER_PATH_LEG_LOCS, clear=None,
                                handle_pt=PAPER_PATH_LEG_HANDLE_PT,
                                ncols=PAPER_PATH_LEG_NCOLS,
                                split_tops=PAPER_PATH_LEG_SPLIT_TOPS,
                                pack=None):
    """The BIGGEST key this panel has room for, in the best corner. [C159]"""
    handles, _labels = _paper_path_handles(curves, witness=witness,
                                           drop_row=drop_row,
                                           drop_rel=drop_rel)
    # `ax` is where the box may go; `clear` is what it must not touch. [C160]
    if clear is None:
        clear = ps.axes_clearance(fig, ax)
    kw = (dict(pack) if pack is not None else
          dict(LEGEND_KW_TIGHT, handletextpad=0.25, labelspacing=0.15,
               borderpad=0.15))
    kw.pop("fontsize", None)
    best = None
    for loc in locs:
        arts, fs, shape, gap = ps.autosize_legend(
            fig, ax, handles, clear, loc=loc,
            ceiling=PAPER_PATH_FS_LEG_CEIL,
            step=PAPER_PATH_FS_LEG_STEP, ncols=ncols,
            split_tops=split_tops,
            min_gap_in=PAPER_PATH_LEG_MIN_GAP_IN, legend_kw=kw,
            handle_pt=handle_pt,
            debug=bool(os.environ.get("LEG_DEBUG")))
        ps.remove_legend(arts)
        if best is None or (fs, gap) > (best[0], best[1]):
            best = (fs, gap, loc)
        # The early exit needs the daylight as well as the size. [C161]
        if fs >= PAPER_PATH_FS_LEG_CEIL and gap >= PAPER_PATH_LEG_MIN_GAP_IN:
            break
    fs, gap, loc = best
    arts, fs, shape, gap = ps.autosize_legend(
        fig, ax, handles, clear, loc=loc, ceiling=fs, floor=fs,
        step=PAPER_PATH_FS_LEG_STEP, ncols=ncols,
        split_tops=split_tops,
        min_gap_in=PAPER_PATH_LEG_MIN_GAP_IN, legend_kw=kw,
        handle_pt=handle_pt)
    print("[key] %.1f pt at %-11s %s, %.1f pt of design-canvas daylight"
          % (fs, loc,
             ("one block, ncol %d" % shape[1]) if shape[0] == "one"
             else ("%d-col corner of %d + a 1-column tail"
                   % (shape[1], shape[2])),
             gap * 72.0), file=sys.stderr)
    return arts[0], fs, shape, gap


def _paper_path_legend(ax, curves, *, loc, witness=False, drop_row=False,
                       fontsize=None, ncol=1):
    """ONE ENTRY PER CURVE: probe row, pressure owner, CHA relation. [C162]"""
    handles, labels = _paper_path_handles(curves, witness=witness,
                                          drop_row=drop_row)
    fs = PAPER_PATH_FS_LEGEND if fontsize is None else fontsize
    leg = ax.legend(
        handles=handles, labels=labels, loc=loc, ncol=ncol,
        **dict(LEGEND_KW_TIGHT, fontsize=fs,
               # handlelength 2.0: a Diff entry has to show its dash. [C163]
               handlelength=2.0, handletextpad=0.25,
               labelspacing=0.15, borderpad=0.15))
    leg._legend_box.align = "left"
    leg.set_zorder(10)
    FRAME_LEGEND(leg)
    return leg


# y title ink -> leftmost y tick label ink, inches. [C164]
PAPER_PATH_YTITLE_GAP_IN = 0.06


def _paper_path_ytitle(fig):
    """The rotated y title, as figure text so one rule places all four."""
    return fig.text(0.0, 0.5, PAIR_YLABEL, rotation=90, ha="left",
                    va="center", fontsize=ps.FS_D_Y_AXIS, color=INK)


def _ink_in(fig, artist):
    """(x0, x1, y0, y1) of an artist's ink, in inches from the canvas corner."""
    fig.canvas.draw()
    bb = artist.get_window_extent(fig.canvas.get_renderer())
    return (bb.x0 / fig.dpi, bb.x1 / fig.dpi,
            bb.y0 / fig.dpi, bb.y1 / fig.dpi)


def _place_ytitle(fig, txt, y_mid_in):
    """Left edge at PAIR_PAD_IN, ink centred on `y_mid_in` (aim, redraw, correct). [C165]"""
    W, H = fig.get_figwidth(), fig.get_figheight()
    for _npass in (1, 2):
        x0, x1, y0, y1 = _ink_in(fig, txt)
        px, py = txt.get_position()
        txt.set_position((px + (PAIR_PAD_IN - x0) / W,
                          py + (y_mid_in - (y0 + y1) / 2.0) / H))


def _paper_path_normal(rows, path, sf, *, iqr, witness=False):
    """Lookup for either path, or Path 3 Alloc, on that path's single y range. [C166]"""
    W = PAPER_PATH_W
    # Path 1 canvas: the strip version's height, key inside the box. [C167]
    strip_extra = 0.0
    H = ((PAPER_PATH1_H + ps.strip_rows_height(2) + ps.STRIP_GAP_IN)
         if path == "1" else PAPER_PATH_H)
    probe_rows = PAPER_PATH_ROWS[path]
    fig = plt.figure(figsize=(W, H))
    ax = fig.add_axes([0.25, 0.22, 0.72, 0.74])
    drawn, _ends, _baselines, curves = _paper_path_lines(
        ax, rows, probe_rows, sf, iqr=iqr, witness=witness)
    peak_bw = None
    if path == "1":
        curve = next(c for c in curves
                     if c["row"] == "intraC" and c["rel"] == "same")
        peak_bw = max(curve["xs"])
        ax.axvline(peak_bw, color="#888888", linestyle=(0, (2.5, 1.1)),
                   linewidth=2.2, zorder=1)
    # Path 1 Alloc x stops at 3 GB/s. [C168]
    xlim, xticks = ((0.0, 3.0), [0, 1, 2, 3]) \
        if (path, sf) == ("1", "alloc") else (X_FIXED, [0, 5, 10, 15])
    ax.set_xlim(*xlim)
    ax.set_xticks(xticks)
    if peak_bw is not None:
        ticks = sorted(xticks + [peak_bw])
        ax.set_xticks(ticks)
        # One `0` at the origin; a tick next to the peak loses its label. [C169]
        ax.set_xticklabels([f"{v:.2f}" if v == peak_bw else
                            ("" if v == 0 or abs(v - peak_bw) < 0.3
                             else str(v)) for v in ticks])
        print(f"[max bw] Path {path} {sf} intraC_same: {peak_bw:.6f} GB/s")
    ylo, yhi = PAPER_PATH_YLIM[path]
    ticks = PAPER_PATH_YTICKS[path]
    if path == "1":
        # Keep zero markers clear of the spine on the shorter canvas.
        ylo = -6.0
        yhi, ticks = PATH1_YFRAME[sf]
    if witness and drawn and (min(drawn) < ylo or max(drawn) > yhi):
        # The witness needs more frame than the probe curves. [C170]
        lo2, hi2 = min(drawn), max(drawn)
        span = max(hi2 - lo2, 1.0)
        ylo, yhi = min(ylo, lo2 - 0.06 * span), max(yhi, hi2 + 0.06 * span)
        ticks = None
        print("[witness] Path %s %s: frame refitted to %.0f..%.0f ns to hold "
              "the residency line" % (path, sf, ylo, yhi), file=sys.stderr)
    ax.set_ylim(ylo, yhi)
    if ticks is not None:
        ax.set_yticks(ticks)
    ax.set_xlabel(PAIR_XLABEL, fontsize=ps.FS_D_X_AXIS, labelpad=ps.D_LABEL_PAD)
    ytitle = _paper_path_ytitle(fig)
    if path == "1":
        ytitle.set_text("Added Latency (ns)")
        # Fit the single vertical title inside the compressed canvas.
        _, _, y0, y1 = _ink_in(fig, ytitle)
        available = H - 2 * PAIR_PAD_IN
        if y1 - y0 > available:
            ytitle.set_fontsize(ytitle.get_fontsize() * available / (y1 - y0))
    frame_axes(ax)

    def place(L, R, B):
        ax.set_position([L / W, B / H,
                         (W - L - R) / W, (H - B - PAIR_PAD_IN - strip_extra) / H])

    def finish(L, R, B):
        # Apply after frame_axes(), which resets every tick label to INK.
        if peak_bw is not None:
            for value, label in zip(ax.get_xticks(), ax.get_xticklabels()):
                if value == peak_bw:
                    label.set_color("#888888")
        title_mid = B + (H - B - PAIR_PAD_IN - strip_extra) / 2.0
        if path == "1":
            _, _, y0, y1 = _ink_in(fig, ytitle)
            title_mid = min(title_mid, H - PAIR_PAD_IN - (y1 - y0) / 2)
        _place_ytitle(fig, ytitle, title_mid)
        # The key is sized after the plot box is final. [C171]
        if path == "1":
            # Path 1: one plain block, shape fixed by PATH1_KEY_NCOL. [C172]
            ncol = PATH1_KEY_NCOL[sf]
            ordered = sorted(curves, key=(
                (lambda c: (c["rel"] != "diff", c["row"] != "intraC"))
                if ncol == 2 else
                (lambda c: (c["row"] != "intraC", c["rel"] != "same"))))
            leg, _fs, _shape, _gap = _paper_path_autosize_legend(
                fig, ax, ordered, witness=witness,
                handle_pt=PATH1_KEY_HANDLE_PT, ncols=(ncol,), split_tops=[],
                pack=PATH1_KEY_PACK)
        else:
            leg, _fs, _shape, _gap = _paper_path_autosize_legend(
                fig, ax, curves, witness=witness,
                drop_rel=((path, sf) in PAPER_PATH_KEY_DROP_REL))
        panel["report"] = [(ax, [], [leg])]
        panel["keyw"] = (ax, leg, "path%s" % path, sf, len(curves))
        if drawn and (max(drawn) > yhi or min(drawn) < ylo):
            print("[y over] Path %s %s spans %.1f..%.1f, outside the "
                  "%.1f..%.0f-ns frame"
                  % (path, sf, min(drawn), max(drawn), ylo, yhi),
                  file=sys.stderr)

    panel = dict(name="Path %s %s" % (path, sf),
                 stem=PAPER_PATH_STEM[(path, sf)], fig=fig, axes=[[ax]],
                 place=place, finish=finish, report=[], keyw=None,
                 left_extra=lambda: _ytitle_width(fig, ytitle))
    return panel


def _ytitle_width(fig, txt):
    """The y title's contribution to the left margin: its ink plus its gap."""
    x0, x1, _y0, _y1 = _ink_in(fig, txt)
    return (x1 - x0) + PAPER_PATH_YTITLE_GAP_IN


# ---- Path 3 on the Path 2 probe-pressure frame (2026-09-18) -------------
# One series per (probe row, victim owner): colour + marker; the CHA relation
# is the line style (solid same, dashed diff), like the iMC arm there. [C221]
PATH3_RW_DASH = (5, 2)                       # plot_probe_pressure.DIFF_DASH
PATH3_RW_HUE = {("interC", "host"): ps.PATH_HUE["InterC"],
                ("interCD_c", "host"): ps.PATH_HUE["InterC/D"],
                ("interC", "dev"): "#3f7fb5"}          # CVD-checked [C221]
PATH3_RW_MARKER = {("interC", "host"): "s", ("interCD_c", "host"): "D",
                   ("interC", "dev"): "o"}
PATH3_RW_LABEL = {("interC", "host"): "InterC", ("interCD_c", "host"): "InterC/D",
                  ("interC", "dev"): "InterC Dev"}
PATH3_RW_ARM_LABEL = {"same": "same CHA", "diff": "diff CHA"}
# The frame: x as the sfb panels, y the Path 3 range; the key corner is the
# first of these with the Path 2 daylight floor, else the widest. [C222]
PATH3_RW_XLIM, PATH3_RW_XTICKS = X_FIXED, [0, 5, 10, 15]
PATH3_RW_KEY_LOCS = ("upper left", "upper right")
PATH3_RW_KEY_MIN_PT = rw.LEGEND_MIN_PT


def _path3_rw_series(curves):
    """The rw series specs, in DRAW ORDER: diff arms first, then same. [C221]"""
    keys = []
    for c in curves:
        k = (c["row"], c["owner"])
        if k not in keys:
            keys.append(k)
    keys.sort(key=lambda k: k[1] != "host")        # host rows first, then dev
    out = []
    for rel in ("diff", "same"):
        for k in keys:
            if not any(c["row"] == k[0] and c["owner"] == k[1]
                       and c["rel"] == rel for c in curves):
                continue
            out.append(dict(probe_path=PATH3_RW_LABEL[k], imc_rel=rel,
                            colour=PATH3_RW_HUE[k], marker=PATH3_RW_MARKER[k],
                            dashes=(PATH3_RW_DASH if rel == "diff" else None),
                            label="%s-%s" % (PATH3_RW_LABEL[k], rel),
                            path_label=PATH3_RW_LABEL[k],
                            arm_label=PATH3_RW_ARM_LABEL[rel]))
    return out


def _path3_rw_rows(curves):
    """plot_lines' curve records -> the row dicts rw_panel.draw_into reads:
    the same delta-p50 and p25/p75-minus-base the sfb panels draw. [C223]"""
    rows = []
    for c in curves:
        k = (c["row"], c["owner"])
        base = c["base"]
        for p, x, y in zip(c["pts"], c["xs"], c["ys"]):
            nan = float("nan")
            rows.append(dict(
                probe_path=PATH3_RW_LABEL[k], imc_rel=c["rel"],
                line_id="%s-%s" % (PATH3_RW_LABEL[k], c["rel"]),
                rate_level=p["rung"], bw_med_gbps=x, dlat_med_ns=y,
                dlat_p25_ns=(p["p25"] - base if p["p25"] is not None else nan),
                dlat_p75_ns=(p["p75"] - base if p["p75"] is not None else nan),
                admitted=1, n_admitted=(p["n"] or 0)))
    return rows


def _paper_path3_rw(rows, sf, *, iqr):
    """One Path 3 panel drawn by rw_panel + finish_path2_panel, so it shares
    the Path 2 probe panels' type, curve style and layout. [C220]"""
    fig0 = plt.figure()
    ax0 = fig0.add_subplot(111)
    _drawn, _ends, _bases, curves = _paper_path_lines(
        ax0, rows, PAPER_PATH_ROWS["3"], sf, iqr=iqr)
    plt.close(fig0)
    series = _path3_rw_series(curves)
    ylo, yhi = PAPER_PATH_YLIM["3"]
    fig, ax = rw.draw_panel(
        _path3_rw_rows(curves), series=series, xlabel=PAIR_XLABEL,
        ylabel=PAIR_YLABEL, xlim=PATH3_RW_XLIM, ylim=(ylo, yhi),
        xticks=PATH3_RW_XTICKS, yticks=PAPER_PATH_YTICKS["3"],
        witness=None, height=PAPER_PATH_H)
    best = None
    for loc in PATH3_RW_KEY_LOCS:
        gap = finish_path2_panel(fig, ax, series, loc=loc)
        if best is None or gap > best[0]:
            best = (gap, loc)
        if gap >= PATH3_RW_KEY_MIN_PT:
            break
    if best[1] != loc:
        gap = finish_path2_panel(fig, ax, series, loc=best[1])
    print("[key] Path 3 %s: %s, %.1f pt daylight to the nearest ink"
          % (sf, best[1], gap), file=sys.stderr)
    rw.report_legend(fig, ax, ax.get_legend(), min_pt=PATH3_RW_KEY_MIN_PT)
    return fig, ax


# Break mark half-size, in inches on the design canvas. [C173]
PAPER_PATH_BREAK_MARK_IN = (0.075, 0.050)


def _draw_break_marks(ax_hi, ax_lo):
    """Draw the diagonal omission marks between two stacked y ranges. [C174]"""
    dx_in, dy_in = PAPER_PATH_BREAK_MARK_IN
    for ax, y in ((ax_hi, 0.0), (ax_lo, 1.0)):
        bb = ax.get_position()
        dx = dx_in / (bb.width * ax.figure.get_figwidth())
        dy = dy_in / (bb.height * ax.figure.get_figheight())
        kw = dict(transform=ax.transAxes, color=INK, clip_on=False,
                  lw=LW_MAIN, solid_capstyle="butt")
        ax.plot((-dx, +dx), (y - dy, y + dy), **kw)
        ax.plot((1 - dx, 1 + dx), (y - dy, y + dy), **kw)


def _unbreak_crossings(fig, ax_hi, ax_lo, *, lo_h, hi_h, gap):
    """Redraw every band-crossing segment as ONE straight line in display space. [C175]"""
    ylo0, ylo1 = ax_lo.get_ylim()
    yhi0, yhi1 = ax_hi.get_ylim()
    s_lo = lambda y: (y - ylo0) / (ylo1 - ylo0) * lo_h
    s_hi = lambda y: lo_h + gap + (y - yhi0) / (yhi1 - yhi0) * hi_h

    def cross(xa, ya, xb, yb):
        """(x leaving the lower range, x entering the upper one), for a
        segment whose low end is (xa, ya) and whose high end is (xb, yb)."""
        sa, sb = s_lo(ya), s_hi(yb)
        at = lambda t: xa + (xb - xa) * (t - sa) / (sb - sa)
        return at(lo_h), at(lo_h + gap)

    def rebuild(xs, ys, want_hi):
        """`xs`/`ys` kept to one range, with each crossing ended on its spine."""
        mine = (lambda y: y >= yhi0) if want_hi else (lambda y: y <= ylo1)
        y_edge = yhi0 if want_hi else ylo1
        out_x, out_y, seams = [], [], []
        for i, (x, y) in enumerate(zip(xs, ys)):
            if mine(y):
                out_x.append(x)
                out_y.append(y)
            if i + 1 >= len(xs):
                continue
            up = ys[i] <= ylo1 and ys[i + 1] >= yhi0
            down = ys[i] >= yhi0 and ys[i + 1] <= ylo1
            if not (up or down):
                continue
            lo_end = (xs[i], ys[i]) if up else (xs[i + 1], ys[i + 1])
            hi_end = (xs[i + 1], ys[i + 1]) if up else (xs[i], ys[i])
            x_out, x_in = cross(*lo_end, *hi_end)
            out_x.append(x_in if want_hi else x_out)
            out_y.append(y_edge)
            seams.append((x_out, x_in))
            if mine(ys[i]):             # leaving: cut the polyline here
                out_x.append(float("nan"))
                out_y.append(float("nan"))
        return out_x, out_y, seams

    inv = fig.transFigure.inverted()
    for ax, want_hi in ((ax_lo, False), (ax_hi, True)):
        for ln in list(ax.lines):
            xs, ys = list(ln.get_xdata()), list(ln.get_ydata())
            if len(xs) < 2:             # a single-point marker
                continue
            new_x, new_y, seams = rebuild(xs, ys, want_hi)
            if not seams:
                continue
            ln.set_data(new_x, new_y)
            if want_hi:                 # one bridge per crossing, not two
                continue
            for x_out, x_in in seams:
                p0 = inv.transform(ax_lo.transData.transform((x_out, ylo1)))
                p1 = inv.transform(ax_hi.transData.transform((x_in, yhi0)))
                fig.add_artist(Line2D(
                    [p0[0], p1[0]], [p0[1], p1[1]],
                    transform=fig.transFigure, clip_on=False,
                    color=ln.get_color(), ls=ln.get_linestyle(),
                    lw=ln.get_linewidth(), alpha=ln.get_alpha(),
                    solid_capstyle="round", zorder=ln.get_zorder()))
                print("[unbreak] %.2f -> %.2f GB/s across the seam"
                      % (x_out, x_in), file=sys.stderr)


# The break geometry, in inches on the design canvas. [C176]
PAPER_PATH_BREAK_GAP_IN = 0.28
# The upper range's share of the plot height. [C177]
PAPER_PATH_BREAK_HI_FRAC = 0.25
#: first-draw rect only; the three-pass fit below replaces it.
PAPER_PATH1_ALLOC_GUESS = (1.20, 0.12, 0.70)


# The TOR-residency preview directory (not sfb_4_figs/). [C184]
WITNESS_PREVIEW_DIR = "tor_witness_preview"

# One probe row per figure. [C185]
WITNESS_ROW_ORDER = [("intraC", "lookup"), ("intraC", "alloc"),
                     ("interD_c", "lookup"), ("interD_c", "alloc"),
                     ("interC", "lookup"), ("interC", "alloc"),
                     ("interCD_c", "lookup"), ("interCD_c", "alloc")]
#: the file name spells the row the way the KEY does (PAIR_ROW_LABEL), so a
#: reader holding `sfb_path1_lookup.pdf` can see which half is which.
WITNESS_ROW_STEM = {"intraC": "intraC", "interD_c": "interD",
                    "interC": "interC", "interCD_c": "interCD"}
# One colour per line on the witness preview. [C186]
WITNESS_ROW_COLOR = {
    ("host", "same"): "#0072B2",     # blue
    ("host", "diff"): "#009E73",     # green
    ("dev", "same"):  "#D55E00",     # vermillion
    ("dev", "diff"):  "#703475",     # purple
}
# One marker per curve on the witness preview. [C187]
WITNESS_ROW_MARKER = {
    ("host", "same"): "o", ("host", "diff"): "s",
    ("dev", "same"): "^", ("dev", "diff"): "D",
}
#: the mixture row is not drawn on these panels; if it ever is, it needs a
#: fifth validated hue, not a fallback.
WITNESS_ROW_FALLBACK = INK

# The right-hand axis title: TOR residency. [C188]
WITNESS_ROW_YLABEL = "TOR residency (ns)"
# One key corner for all eight witness panels. [C189]
WITNESS_ROW_LEGEND_LOC = "upper right"
# Data-span padding for the witness frames. [C190]
WITNESS_ROW_PAD_FRAC = 0.07
# The smallest frame either axis may have (0-30 ns). [C191]
WITNESS_ROW_MIN_SPAN_NS = 30.0
# The key gets its own band; the frame grows for it. [C192]
WITNESS_ROW_KEY_GAP_IN = 0.07
# ...but the band is capped. [C193]
WITNESS_ROW_KEY_BAND_MAX = 0.55
# One key column up to this many entries. [C194]
WITNESS_ROW_KEY_1COL_MAX = 3


def _witness_key_ncol(curves, *, witness=True):
    """Columns for a preview panel's key -- see WITNESS_ROW_KEY_1COL_MAX."""
    n = len(curves) + (1 if witness else 0)
    return 1 if n <= WITNESS_ROW_KEY_1COL_MAX else 2
#: the delta above which Path 1's device Alloc curve leaves the lower range.
#: Only interD_c/alloc has anything there (7020 ns against a 9-ns host curve).
WITNESS_ROW_BREAK_CUT = 1000.0


def _nice_ticks(lo, hi, nmax=5):
    """The DENSEST 1/2/2.5/5 x 10^k grid inside [lo, hi] with at most `nmax` ticks. [C195]"""
    if not (hi > lo):
        return [lo]
    span = hi - lo
    mag = 10.0 ** math.floor(math.log10(span / max(2, nmax)))
    for k in range(8):
        for m in (1, 2, 2.5, 5):
            step = m * mag * (10.0 ** k)
            t0 = math.ceil(lo / step - 1e-9) * step
            n = int(math.floor((hi - t0) / step + 1e-9)) + 1
            if 0 < n <= nmax:
                return [0.0 if abs(t0 + i * step) < step * 1e-6
                        else round(t0 + i * step, 10) for i in range(n)]
    return []


def _witness_frame(vals, *, nmax=6, zero=True, band=0.0, at_top=True):
    """(lo, hi, ticks) holding `vals`, with room under the lowest point. [C196]"""
    vals = [v for v in vals if v == v]
    lo_d = min(vals + ([0.0] if zero else []))
    hi_d = max(vals + ([0.0] if zero else []))
    # The minimum span grows upward. [C197]
    if hi_d - lo_d < WITNESS_ROW_MIN_SPAN_NS:
        hi_d = lo_d + WITNESS_ROW_MIN_SPAN_NS
    span = max(hi_d - lo_d, 1.0)
    lo, hi = lo_d - WITNESS_ROW_PAD_FRAC * span, hi_d + WITNESS_ROW_PAD_FRAC * span
    if band > 0.0:
        extra = (hi - lo) * band / (1.0 - band)
        if at_top:
            hi += extra
        else:
            lo -= extra
    ticks = _nice_ticks(lo, hi, nmax)
    if ticks and hi - ticks[-1] < 0.03 * span:
        hi = ticks[-1] + 0.06 * span
    if ticks and ticks[0] - lo < 0.03 * span:
        lo = ticks[0] - 0.06 * span
    return lo, hi, ticks


def _leg_height_in(fig, leg):
    """The key's own height in inches -- set by its type and its entry count,
    so it does not move when the shared margin fit moves the plot box."""
    fig.canvas.draw()
    return leg.get_window_extent(fig.canvas.get_renderer()).height / fig.dpi


def _key_band(leg_h_in, box_h_in):
    """The fraction of a `box_h_in` tall plot box the key needs to itself."""
    return min((leg_h_in + WITNESS_ROW_KEY_GAP_IN) / max(box_h_in, 0.1),
               WITNESS_ROW_KEY_BAND_MAX)


def _witness_right_frame(vals, left_lo, left_hi, *, nmax=5):
    """The right frame: fitted to the witness, on its own scale. [C198]"""
    del left_lo, left_hi                      # see the docstring
    vals = [v for v in vals if v == v] or [0.0]
    return _witness_frame(vals, nmax=nmax)


def _witness_ytitle(fig):
    """The RIGHT y title, as figure text. [C199]"""
    return fig.text(1.0, 0.5, WITNESS_ROW_YLABEL, rotation=90, ha="right",
                    va="center", fontsize=ps.FS_D_Y_AXIS, color=INK)


def _place_ytitle_right(fig, txt, y_mid_in):
    """_place_ytitle()'s mirror: right edge at PAIR_PAD_IN from the canvas."""
    W, H = fig.get_figwidth(), fig.get_figheight()
    for _npass in (1, 2):
        x0, x1, y0, y1 = _ink_in(fig, txt)
        px, py = txt.get_position()
        txt.set_position((px + ((W - PAIR_PAD_IN) - x1) / W,
                          py + (y_mid_in - (y0 + y1) / 2.0) / H))


def _witness_right_width(fig, ax_w, txt):
    """The right margin the witness axis needs: tick labels + gap + title."""
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    box = ax_w.get_window_extent(rend)
    lbl = [t for t in ax_w.get_yticklabels() if t.get_text()]
    ticks_w = ((max(t.get_window_extent(rend).x1 for t in lbl) - box.x1)
               / fig.dpi) if lbl else 0.0
    x0, x1, _y0, _y1 = _ink_in(fig, txt)
    return ticks_w + (x1 - x0) + PAPER_PATH_YTITLE_GAP_IN


# (owner, cha_rel) -> the witness style key; same_set folds into same. [C200]
def _witness_row_key(owner, rel):
    return (owner, "diff" if rel == "diff" else "same")


def _witness_row_style(owner, rel, release):
    """Every measured line solid, one width, one alpha, its own marker. [C201]"""
    st = dict(ls="-", lw=LW_MAIN, alpha=1.00,
              marker=WITNESS_ROW_MARKER.get(_witness_row_key(owner, rel), "o"))
    base = release.rstrip("?")
    if base not in PLAIN_RELEASES and base in RELEASE_LS:
        st["ls"] = RELEASE_LS[base]
    return st


def _witness_row_lines(ax, rows, row, sf, *, iqr, witness_ax):
    """One probe row's curves: colour, marker and key entry all per curve."""
    return plot_lines(
        ax, rows, (row,), sf, ctl=False, iqr=iqr, witness=witness_ax is not None,
        witness_ax=witness_ax, style_of=_witness_row_style,
        color_of=lambda r, owner, rel, release: WITNESS_ROW_COLOR.get(
            _witness_row_key(owner, rel), WITNESS_ROW_FALLBACK))


def _witness_twin(ax):
    """The witness's own axes, UNDER the measured lines. [C202]"""
    axw = ax.twinx()
    ax.set_zorder(axw.get_zorder() + 1)
    ax.patch.set_visible(False)
    return axw


def _witness_row_normal(rows, row, sf, *, iqr):
    """One probe row on one canvas: probe delta left, TOR residency right."""
    W, H = PAPER_PATH_W, PAPER_PATH_H
    fig = plt.figure(figsize=(W, H))
    ax = fig.add_axes([0.25, 0.22, 0.60, 0.74])
    axw = _witness_twin(ax)
    drawn, _ends, _baselines, curves = _witness_row_lines(
        ax, rows, row, sf, iqr=iqr, witness_ax=axw)
    res = [v for c in curves for v in (c.get("res_ns") or []) if v is not None]
    ax.set_xlim(*X_FIXED)
    ax.set_xticks([0, 5, 10, 15])
    ax.set_xlabel(PAIR_XLABEL, fontsize=ps.FS_D_X_AXIS, labelpad=ps.D_LABEL_PAD)
    ytitle = _paper_path_ytitle(fig)
    wtitle = _witness_ytitle(fig)
    loc = WITNESS_ROW_LEGEND_LOC
    leg = _paper_path_legend(ax, curves, witness=True, loc=loc, drop_row=True,
                             ncol=_witness_key_ncol(curves))
    at_top = loc.startswith("upper")
    leg_h = _leg_height_in(fig, leg)
    frm = {}

    def frames(box_h):
        """Both y frames, re-cut for a plot box `box_h` inches tall. [C203]"""
        band = _key_band(leg_h, box_h)
        ylo, yhi, yticks = _witness_frame(drawn or [0.0], band=band,
                                          at_top=at_top)
        ax.set_ylim(ylo, yhi)
        ax.set_yticks(yticks)
        wlo, whi, wticks = _witness_right_frame(res, ylo, yhi)
        axw.set_ylim(wlo, whi)
        axw.set_yticks(wticks)
        frame_axes(ax, secondary=(axw,))
        frm.update(ylo=ylo, yhi=yhi, wlo=wlo, whi=whi)

    frames(H - PAPER_PATH1_ALLOC_GUESS[2] - PAIR_PAD_IN)

    def place(L, R, B):
        box = [L / W, B / H, (W - L - R) / W, (H - B - PAIR_PAD_IN) / H]
        ax.set_position(box)
        axw.set_position(box)          # a twin does not follow set_position()
        frames(H - B - PAIR_PAD_IN)

    def finish(L, R, B):
        mid = B + (H - B - PAIR_PAD_IN) / 2.0
        _place_ytitle(fig, ytitle, mid)
        _place_ytitle_right(fig, wtitle, mid)
        print("[frame] %s/%s: left %.1f..%.1f, right %.1f..%.1f, key band "
              "%.0f%% at the %s"
              % (row, sf, frm["ylo"], frm["yhi"], frm["wlo"], frm["whi"],
                 100 * _key_band(leg_h, H - B - PAIR_PAD_IN),
                 "top" if at_top else "bottom"), file=sys.stderr)
        if drawn and (max(drawn) > frm["yhi"] or min(drawn) < frm["ylo"]):
            print("[y over] %s %s spans %.1f..%.1f, outside the %.1f..%.0f-ns "
                  "frame" % (row, sf, min(drawn), max(drawn),
                             frm["ylo"], frm["yhi"]), file=sys.stderr)
        if res and (max(res) > frm["whi"] or min(res) < frm["wlo"]):
            print("[y over] %s %s witness spans %.1f..%.1f, outside the "
                  "%.1f..%.0f-ns right frame"
                  % (row, sf, min(res), max(res), frm["wlo"], frm["whi"]),
                  file=sys.stderr)

    return dict(name="%s %s" % (row, sf),
                stem="sfb_%s_%s" % (WITNESS_ROW_STEM[row], sf),
                fig=fig, axes=[[ax]], place=place, finish=finish,
                report=[(ax, [], [leg])],
                keyw=(ax, leg, row, sf, len(curves)),
                left_extra=lambda: _ytitle_width(fig, ytitle),
                right_extra=lambda: _witness_right_width(fig, axw, wtitle))


def _witness_row_break(rows, row, sf, *, iqr):
    """_witness_row_normal() for the one row whose deltas need a broken axis. [C204]"""
    W, H = PAPER_PATH_W, PAPER_PATH_H
    fig = plt.figure(figsize=(W, H))
    L0, R0, B0 = PAPER_PATH1_ALLOC_GUESS
    T, gap = PAIR_PAD_IN, PAPER_PATH_BREAK_GAP_IN
    heights, hook = {}, {}

    def place(L, R, B):
        usable = H - B - T - gap
        hi_h = usable * PAPER_PATH_BREAK_HI_FRAC
        lo_h = usable - hi_h
        x0, width = L / W, (W - L - R) / W
        ax_lo.set_position([x0, B / H, width, lo_h / H])
        axw.set_position([x0, B / H, width, lo_h / H])
        ax_hi.set_position([x0, (B + lo_h + gap) / H, width, hi_h / H])
        heights.update(lo=lo_h, hi=hi_h)
        # The key band depends on the lower range's placed height. [C205]
        if "frames" in hook:
            hook["frames"](lo_h)

    ax_lo = fig.add_axes([L0 / W, B0 / H, (W - L0 - R0) / W, 0.5])
    ax_hi = fig.add_axes([L0 / W, 0.7, (W - L0 - R0) / W, 0.2], sharex=ax_lo)
    axw = _witness_twin(ax_lo)
    place(L0, R0, B0)

    _drawn_hi, _e_hi, _b_hi, _c_hi = _witness_row_lines(
        ax_hi, rows, row, sf, iqr=iqr, witness_ax=None)
    drawn, _ends, _baselines, curves = _witness_row_lines(
        ax_lo, rows, row, sf, iqr=iqr, witness_ax=axw)
    res = [v for c in curves for v in (c.get("res_ns") or []) if v is not None]
    for ax in (ax_hi, ax_lo):
        ax.set_xlim(*X_FIXED)
        ax.set_xticks([0, 5, 10, 15])
    low = [y for y in drawn if y < WITNESS_ROW_BREAK_CUT]
    high = [y for y in drawn if y >= WITNESS_ROW_BREAK_CUT]
    hi_lo, hi_hi, hi_ticks = _witness_frame(high or [1.0], nmax=2, zero=False)
    ax_hi.set_ylim(hi_lo, hi_hi)
    ax_hi.set_yticks(hi_ticks)
    ax_lo.set_xlabel(PAIR_XLABEL, fontsize=ps.FS_D_X_AXIS,
                     labelpad=ps.D_LABEL_PAD)
    ytitle = _paper_path_ytitle(fig)
    wtitle = _witness_ytitle(fig)
    for ax in (ax_hi, ax_lo):
        frame_axes(ax)
    ax_hi.tick_params(axis="x", which="both", bottom=False, labelbottom=False)
    ax_hi.spines["bottom"].set_visible(False)
    ax_lo.spines["top"].set_visible(False)
    loc = WITNESS_ROW_LEGEND_LOC
    leg = _paper_path_legend(ax_lo, curves, witness=True, loc=loc,
                             drop_row=True, ncol=_witness_key_ncol(curves))
    at_top = loc.startswith("upper")
    leg_h = _leg_height_in(fig, leg)
    frm = {}

    def frames(box_h):
        """The LOWER range and its witness twin, re-cut for its placed height. [C206]"""
        band = _key_band(leg_h, box_h)
        lo_lo, lo_hi, lo_ticks = _witness_frame(low or [0.0], band=band,
                                                at_top=at_top)
        ax_lo.set_ylim(lo_lo, lo_hi)
        ax_lo.set_yticks(lo_ticks)
        wlo, whi, wticks = _witness_right_frame(res, lo_lo, lo_hi)
        axw.set_ylim(wlo, whi)
        axw.set_yticks(wticks)
        frame_axes(ax_lo, secondary=(axw,))
        ax_lo.spines["top"].set_visible(False)
        frm.update(lo_lo=lo_lo, lo_hi=lo_hi)

    hook["frames"] = frames
    frames((H - B0 - T - gap) * (1.0 - PAPER_PATH_BREAK_HI_FRAC))

    def finish(L, R, B):
        mid = B + (H - B - T) / 2.0
        _place_ytitle(fig, ytitle, mid)
        _place_ytitle_right(fig, wtitle, B + heights["lo"] / 2.0)
        print("[frame] %s/%s: left %.1f..%.1f + %.0f..%.0f, right %.1f..%.1f, "
              "key band %.0f%% at the %s"
              % (row, sf, frm["lo_lo"], frm["lo_hi"], hi_lo, hi_hi,
                 axw.get_ylim()[0], axw.get_ylim()[1],
                 100 * _key_band(leg_h, heights["lo"]),
                 "top" if at_top else "bottom"), file=sys.stderr)
        _unbreak_crossings(fig, ax_hi, ax_lo, lo_h=heights["lo"],
                           hi_h=heights["hi"], gap=gap)
        _draw_break_marks(ax_hi, ax_lo)
        stray = [y for y in drawn
                 if not (frm["lo_lo"] <= y <= frm["lo_hi"]
                         or hi_lo <= y <= hi_hi)]
        if stray:
            print("[y over] %s %s: %d value(s) in neither range "
                  "(%.1f..%.0f, %.0f..%.0f), worst %.1f ns"
                  % (row, sf, len(stray), frm["lo_lo"], frm["lo_hi"],
                     hi_lo, hi_hi, max(stray, key=abs)), file=sys.stderr)

    return dict(name="%s %s" % (row, sf),
                stem="sfb_%s_%s" % (WITNESS_ROW_STEM[row], sf),
                fig=fig, axes=[[ax_hi], [ax_lo]], place=place, finish=finish,
                report=[(ax_lo, [], [leg])],
                keyw=(ax_lo, leg, row, sf, len(curves)),
                left_extra=lambda: _ytitle_width(fig, ytitle),
                right_extra=lambda: _witness_right_width(fig, axw, wtitle))


def _witness_row_panel(rows, row, sf, *, iqr):
    """The right builder for this row: broken axis only where one is needed."""
    if (row, sf) == ("interD_c", "alloc"):
        return _witness_row_break(rows, row, sf, iqr=iqr)
    return _witness_row_normal(rows, row, sf, iqr=iqr)


def draw_witness_row_preview(rows, *, iqr, out_dir):
    """The eight per-row witness preview panels, PDF and PNG. [C207]"""
    pdir = os.path.join(out_dir, WITNESS_PREVIEW_DIR)
    os.makedirs(pdir, exist_ok=True)
    made = []
    with design_style(), swap_globals(**_PANEL_STYLE_DESIGN):
        panels = [_witness_row_panel(rows, row, sf, iqr=iqr)
                  for row, sf in WITNESS_ROW_ORDER]
        for _npass in (1, 2, 3):
            L = R = B = 0.0
            for p in panels:
                l, r, b = _fit_cell_margins(p["fig"], p["axes"],
                                            pad_in=PAIR_PAD_IN)
                L = max(L, l[0] + p["left_extra"]())
                R = max(R, r, p["right_extra"]() + PAIR_PAD_IN)
                B = max(B, b)
            for p in panels:
                p["place"](L, R, B)
        for p in panels:
            p["finish"](L, R, B)
            over = ps.ink_overflow(p["fig"])
            if over:
                print("[ink] %s: %d text(s) leave the canvas: %s"
                      % (p["name"], len(over), over[:4]), file=sys.stderr)
            _report_key_width(*p["keyw"])
            _report_boxes(p["fig"], p["report"])
            p["fig"].savefig(os.path.join(pdir, p["stem"] + ".pdf"))
            p["fig"].savefig(os.path.join(pdir, p["stem"] + ".png"), dpi=200)
            plt.close(p["fig"])
            made.append(os.path.join(WITNESS_PREVIEW_DIR, p["stem"]))
    return made


def draw_paper_path_panel_files(rows, *, paths, iqr, out_dir, witness=True,
                                preview=True):
    """Write the four copy-ready Figure 5 panels, one PDF and one PNG each
    (all built first, then fitted with one shared margin). [C208]
    """
    iqr = iqr or SHIPPED_SPREAD        # these four always carry their bars
    panel_dir = os.path.join(out_dir, PAPER_PATH_PANEL_DIR)
    os.makedirs(panel_dir, exist_ok=True)
    filtered = [r for r in rows
                if (r["row"], r["sf"], r["owner"], r["rel"], r["release"])
                not in PAIR_DROP_LINES]
    made = []
    # Design type and ink for the duration. [C209]
    with design_style(), swap_globals(**_PANEL_STYLE_DESIGN):
        # Path 3: the Path 2 probe-pressure frame, saved here directly. [C220]
        if "3" in paths and witness:
            print("[witness] the Path 3 panels carry no witness line on the "
                  "Path 2 frame; see tor_witness_preview/", file=sys.stderr)
        for sf in SFS if "3" in paths else ():
            fig, ax = _paper_path3_rw(filtered, sf, iqr=iqr)
            stem = PAPER_PATH_STEM[("3", sf)]
            over = ps.ink_overflow(fig)
            if over:
                print("[ink] Path 3 %s: %d text(s) leave the canvas: %s"
                      % (sf, len(over), over[:4]), file=sys.stderr)
            fig.savefig(os.path.join(panel_dir, stem + ".pdf"))
            plt.close(fig)
            made.append(os.path.join(PAPER_PATH_PANEL_DIR, stem))
        panels = []
        for path in [p for p in paths if p != "3"]:
            panels.append(_paper_path_normal(filtered, path, "lookup",
                                             iqr=iqr, witness=witness))
            panels.append(_paper_path_normal(filtered, path, "alloc",
                                              iqr=iqr, witness=witness))
        # THREE PASSES: moving an axes moves the labels just measured, and the
        # third pass is what proves the second converged.
        for npass in (1, 2, 3):
            L = R = B = 0.0
            for p in panels:
                l, r, b = _fit_cell_margins(p["fig"], p["axes"],
                                            pad_in=PAIR_PAD_IN)
                # The y title's ink and gap are added to the fitted left margin. [C210]
                L = max(L, l[0] + p["left_extra"]())
                R, B = max(R, r), max(B, b)
            for p in panels:
                p["place"](L, R, B)
            if not panels:
                break
            panel_h = panels[0]["fig"].get_figheight()
            print("[panel] pass %d: canvas %.3f x %.3f in; box %.3f x %.3f; "
                  "left %.3f right %.3f bottom %.3f top %.3f in"
                  % (npass, PAPER_PATH_W, panel_h,
                     PAPER_PATH_W - L - R, panel_h - B - PAIR_PAD_IN,
                     L, R, B, PAIR_PAD_IN), file=sys.stderr)
        for p in panels:
            p["finish"](L, R, B)
            over = ps.ink_overflow(p["fig"])
            if over:
                print("[ink] %s: %d text(s) leave the canvas: %s"
                      % (p["name"], len(over), over[:4]), file=sys.stderr)
            _report_key_width(*p["keyw"])
            _report_boxes(p["fig"], p["report"])
            #: PDF ONLY -- see PAIR_PANEL_DIR.  The 600 dpi PNG preview that
            #: used to be written here is gone with it.
            p["fig"].savefig(os.path.join(panel_dir, p["stem"] + ".pdf"))
            plt.close(p["fig"])
            made.append(os.path.join(PAPER_PATH_PANEL_DIR, p["stem"]))
    # The per-row witness preview. [C211]
    if preview:
        made.extend(draw_witness_row_preview(filtered, iqr=iqr,
                                             out_dir=out_dir))
    return made


# --------------------------------------------------------------- mixture row
def read_mixture_rows(path):
    """data/summary_mixture.csv -> the rows plot_sfb draws (plotted = 1 only:
    ds §4.2 says a P run more than once is drawn from its newest campaign)."""
    out = []
    with open(path) as f:
        for r in csv.DictReader(f):
            if r.get("plotted") != "1":
                continue
            g = lambda k: (float(r[k]) if r.get(k) not in (None, "") else None)
            out.append(dict(P=int(r["P"]), dev=g("dev_delta_ns"), host=g("host_delta_ns"),
                            host_p25=g("host_p25_rung10"), host_p75=g("host_p75_rung10"),
                            host_p50_0=g("host_p50_rung0"), t_op=g("t_op_ns"),
                            ev10=g("sf_evict_per_s_rung10"), ev0=g("sf_evict_per_s_rung0"),
                            resident=r.get("resident") == "1", run=r.get("run_id")))
    return sorted(out, key=lambda r: r["P"])


def _zigzag(fig, x, y, *, horizontal=False):
    """One scale-break mark centred at (x, y) in figure coordinates. [C212]"""
    import paperstyle as ps
    from matplotlib.patches import Rectangle
    fx, fy = 1.0 / fig.get_figwidth(), 1.0 / fig.get_figheight()
    lo, hi = 0.028, 0.012
    if not horizontal:
        w, h = 2.4 * hi * fx, 2 * lo * fy
        zx = [x + hi * fx, x - hi * fx, x + hi * fx, x - hi * fx]
        zy = [y - lo * fy, y - (lo / 3.25) * fy, y + (lo / 3.25) * fy, y + lo * fy]
    else:
        w, h = 2 * lo * fx, 2.4 * hi * fy
        zy = [y + hi * fy, y - hi * fy, y + hi * fy, y - hi * fy]
        zx = [x - lo * fx, x - (lo / 3.25) * fx, x + (lo / 3.25) * fx, x + lo * fx]
    fig.add_artist(Rectangle((x - w / 2.0, y - h / 2.0), w, h,
                             facecolor=fig.get_facecolor(), edgecolor="none",
                             transform=fig.transFigure, zorder=9))
    fig.add_artist(Line2D(zx, zy, transform=fig.transFigure, color=INK,
                          lw=SPINE_LW, zorder=10, solid_capstyle="round"))


def _corner_zero(fig, ax, *, x_break, y_break_log=None):
    """ONE '0' at the origin corner plus a scale-break mark on each spine that
    omits the 0 -> first-tick interval. [C213]
    """
    import paperstyle as ps
    pos = ax.get_position()
    x0, x1 = ax.get_xlim()
    fx = (x_break - x0) / (x1 - x0)
    _zigzag(fig, pos.x0 + 0.25 * fx * pos.width, pos.y0, horizontal=True)
    if y_break_log:
        ylo, yhi, t1 = y_break_log
        ly = (math.log(t1) - math.log(ylo)) / (math.log(yhi) - math.log(ylo))
        _zigzag(fig, pos.x0, pos.y0 + 0.25 * ly * pos.height)
    ax.annotate("0", xy=(0, 0), xycoords="axes fraction",
                xytext=(0, -(ps.TICK_LEN + ps.TICK_PAD)), textcoords="offset points",
                ha="center", va="top", fontsize=FS_TICK, color=INK, zorder=6,
                annotation_clip=False)


def draw_mixture_axes(mrows, *, ax_lat, ax_ev, iqr):
    """The third row of the merged sheet (ds §4.2).  Returns the two panels'
    legend boxes, in panel order. [C214]
    """
    import paperstyle as ps
    P = [r["P"] for r in mrows]
    xs_ways = [MIX_WAYS, MIX_WAYS]

    # ---- left: who pays ------------------------------------------------
    top, ticks = MIX_YLIM_LAT
    lo = -PAIR_Y_GUTTER * top
    for owner, key in (("dev", "dev"), ("host", "host")):
        ys = [r[key] for r in mrows]
        col = OWNER_COLOR[owner]
        # the flatter line is painted last so it reads as a line on y = 0
        # (log.md §3.5.1), same rule as plot_lines
        z = 4.0 if owner == "dev" else 4.4
        ax_lat.plot(P, ys, color=col, ls="-", lw=LW_MAIN, zorder=z, solid_capstyle="round")
        ax_lat.plot(P, ys, marker=PAIR_MARKER["intraC"], ms=MS, mew=MEW, mec=col,
                    mfc=col, ls="none", zorder=z + 1)
        if iqr and owner == "host":
            lo_e = [r["host"] - (r["host_p25"] - r["host_p50_0"]) for r in mrows]
            hi_e = [(r["host_p75"] - r["host_p50_0"]) - r["host"] for r in mrows]
            ax_lat.errorbar(P, ys, yerr=[lo_e, hi_e], fmt="none", ecolor=col,
                            elinewidth=IQR_LW, capsize=IQR_CAP, capthick=IQR_LW,
                            alpha=0.9, zorder=3)
    ax_lat.plot(xs_ways, [lo, top], color=INK, ls=_dash((0, (1, 1)), LW_MAIN),
                lw=0.5 * LW_MAIN, alpha=0.6, zorder=1)
    ax_lat.text(MIX_WAYS - 0.15, top * 0.97, "%d ways" % MIX_WAYS, ha="right", va="top",
                fontsize=FS_ANNOT, color=INK, zorder=6)
    ax_lat.set_xlim(*MIX_X)
    ax_lat.set_xticks(MIX_XTICKS)
    ax_lat.set_ylim(lo, top)
    ax_lat.set_yticks(ticks)
    ax_lat.set_xlabel(MIX_XLABEL, fontsize=FS_AXIS, labelpad=ps.LABEL_PAD)
    # The mixture row's own y titles. [C215]
    ax_lat.set_ylabel(PAIR_YLABEL, fontsize=ps.FS_D_Y_AXIS, labelpad=ps.LABEL_PAD)
    frame_axes(ax_lat)
    handles = [Line2D([], [], color=OWNER_COLOR[o], ls="-", lw=LW_MAIN,
                      marker=PAIR_MARKER["intraC"], ms=MS, mfc=OWNER_COLOR[o],
                      mec=OWNER_COLOR[o]) for o in ("host", "dev")]
    labels = [MIX_LABEL["host"], MIX_LABEL["dev"]]
    tag = ax_lat.legend(handles=handles, labels=labels, ncol=1, title="Mixture",
                        loc=MIX_TAG_LOC["lat"], **dict(LEGEND_KW_TIGHT, handlelength=1.6))
    tag.get_title().set_fontsize(FS_ANNOT)
    tag.get_title().set_color(INK)
    tag._legend_box.align = "left"
    tag.set_zorder(10)

    # ---- right: what the filter does ------------------------------------
    ylo, yhi = MIX_YLIM_EV
    ev = [r["ev10"] for r in mrows]
    col = OWNER_COLOR["host"]
    ax_ev.set_yscale("log")
    ax_ev.plot(P, ev, color=col, ls="-", lw=LW_MAIN, zorder=4, solid_capstyle="round")
    ax_ev.plot(P, ev, marker=PAIR_MARKER["intraC"], ms=MS, mew=MEW, mec=col, mfc=col,
               ls="none", zorder=5)
    ax_ev.plot(xs_ways, [ylo, yhi], color=INK, ls=_dash((0, (1, 1)), LW_MAIN),
               lw=0.5 * LW_MAIN, alpha=0.6, zorder=1)
    ax_ev.text(MIX_WAYS - 0.15, yhi * 0.6, "%d ways" % MIX_WAYS, ha="right", va="top",
               fontsize=FS_ANNOT, color=INK, zorder=6)
    ax_ev.set_xlim(*MIX_X)
    ax_ev.set_xticks(MIX_XTICKS)
    ax_ev.set_ylim(ylo, yhi)
    ax_ev.set_yticks(MIX_EV_TICKS)
    ax_ev.set_yticklabels(MIX_EV_TICKLABELS)
    ax_ev.yaxis.set_minor_locator(matplotlib.ticker.NullLocator())
    ax_ev.set_xlabel(MIX_XLABEL, fontsize=FS_AXIS, labelpad=ps.LABEL_PAD)
    ax_ev.set_ylabel(MIX_EV_YLABEL, fontsize=ps.FS_D_Y_AXIS, labelpad=ps.LABEL_PAD)
    frame_axes(ax_ev)
    tag = ax_ev.legend(handles=[Line2D([], [], color=col, ls="-", lw=1.0,
                                       marker=PAIR_MARKER["intraC"], ms=MS,
                                       mfc=col, mec=col)],
                       labels=[MIX_LABEL["pool"]], ncol=1,
                       loc=MIX_TAG_LOC["ev"], **dict(LEGEND_KW_TIGHT, handlelength=1.6))
    tag.get_title().set_fontsize(FS_ANNOT)
    tag.get_title().set_color(INK)
    tag._legend_box.align = "left"
    tag.set_zorder(10)
    return [ax_lat.get_legend()], [ax_ev.get_legend()]


def stem_for(name, *, ctl, quick):
    """The file stem: `sfb_<name>`, plus the two prefixes that say which
    selection produced it (ds §7.5).  `sfb_rrq_ctl_` marks the xsock path
    control so it can never be confused with a figure-A panel, and `demo_`
    marks the quick campaign so it can never be pasted into the paper."""
    return (DEMO_PREFIX if quick else "") + (CTL_STEM if ctl else MAIN_STEM) + name


def annot_note(*, ctl, iqr):
    """The method footnote of the annotated rendering: the three channels, the
    y clipping and WHICH selection this file is, because that PNG travels on
    its own.  Keep it terse -- save_annotated() grows the strip to fit, but a
    footnote longer than the figure is not read."""
    colour = ("colour: cross-socket requester, the RRQ path control (SF X "
              "allocates nothing for it)"
              if ctl else "colour: victim owner (host core / CXL device)")
    site = ("press_site = xsock only; figure A draws press_site = home."
            if ctl else "press_site = xsock is drawn in sfb_rrq_ctl_*.")
    return ("x: pressure achieved BW (GB/s). y: Δ p50 = p50(rung) − p50(rung 0); "
            f"base in tag. {colour}; style: diff / same CHA / same sets "
            f"(K={MAIN_K}), dash-dot = cleanevict (no victim), white stitches "
            f"= G14 failed; hollow: G1 < {G1_FLOOR}. y is FITTED TO THIS PANEL, "
            "so heights are not comparable between panels -- read the axis; "
            f"every value is in summary_sfb.csv. {site}"
            + (" I-bars: sample p25-p75." if iqr else "")
            + " Spec: 2026-08-21-ldir-sf-busy-ds §7.5.")


def save_annotated(fig, ax, path, *, title, note):
    """The third rendering (FIGURE_ANATOMY): the clean canvas plus a title
    strip above and a method footnote below, so the PNG is self-contained
    when it is pasted into a README or a chat.  Grown on a NEW canvas so the
    clean figure's every pt stays untouched; never goes into the paper."""
    import textwrap
    from matplotlib.figure import Figure
    w, h = fig.get_figwidth(), fig.get_figheight()
    # The footnote is clipped if longer than the strip. [C216]
    note_lines = textwrap.wrap(note, NOTE_WRAP)
    strip_t = 0.18
    strip_b = 0.50 + max(0, len(note_lines) - 6) * NOTE_LINE_IN
    big = Figure(figsize=(w, h + strip_t + strip_b))
    big.patch.set_facecolor("white")
    # re-draw the clean figure as an image so nothing inside it can move
    import io
    from PIL import Image
    buf = io.BytesIO()
    fig.savefig(buf, dpi=300, format="png")
    buf.seek(0)
    im = Image.open(buf)
    axi = big.add_axes([0, strip_b / (h + strip_t + strip_b), 1, h / (h + strip_t + strip_b)])
    axi.imshow(im)
    axi.set_axis_off()
    big.text(0.01, 1 - 0.5 * strip_t / (h + strip_t + strip_b), title, fontsize=FS_AXIS,
             color=INK, ha="left", va="center", fontweight="bold")
    big.text(0.01, 0.5 * strip_b / (h + strip_t + strip_b),
             "\n".join(note_lines), fontsize=NOTE_FS, color=INK,
             ha="left", va="center")
    big.savefig(path, dpi=300)


# ------------------------------------------------------------------ K sweep
K_STYLE = {2048: dict(ls="-", marker="o"), 512: dict(ls=(0, (4, 1.5)), marker="s"),
           128: dict(ls=(0, (1, 1)), marker="^"), 32: dict(ls=(0, (3, 1, 1, 1)), marker="D")}
K_COLOR = {2048: "#0b0b0b", 512: "#2a78d6", 128: "#2a78d6", 32: "#2a78d6"}


def draw_k_sweep(rows, row, *, iqr, demo, out_dir, with_legend, quick=False):
    """ds §7.5: the K dose figure -- panel = probe row, x = BW, lines = the
    `same_set` family of lookup.host at K in {512, 128, 32} plus `same` as the
    K = 2048 reference.  One owner (host), one sf (lookup): the question here is
    the set-sharing dose, not the owner."""
    sel = [r for r in rows if r["row"] == row and r["sf"] == "lookup" and r["owner"] == "host"
           and (r["rel"] == "same" or r["rel"] == "same_set")]
    groups = {}
    for r in sel:
        k = 2048 if r["rel"] == "same" else r["k"]
        groups.setdefault(k, []).append(r)
    if not groups:
        return None
    fig, ax = new_figure("full")
    fig.subplots_adjust(top=1 - TOP_PAD_IN / fig.get_figheight(), right=0.985)
    base = None
    xmax = 0.0
    hs = []
    for k in sorted(groups, reverse=True):
        pts = sorted(groups[k], key=lambda r: r["rung"])
        p0 = next((p for p in pts if p["rung"] == 0), None)
        if p0 is None:
            continue
        base = base if base is not None else p0["p50"]
        xs = [p["bps"] / 1e9 for p in pts]
        ys = [p["p50"] - p0["p50"] for p in pts]
        xmax = max(xmax, max(xs))
        st = K_STYLE.get(k, K_STYLE[32])
        col = K_COLOR.get(k, "#2a78d6")
        ax.plot(xs, ys, color=col, ls=st["ls"], lw=LW_MAIN, zorder=4)
        for p, x, y in zip(pts, xs, ys):
            ok = (p["g1"] is None) or (p["g1"] >= G1_FLOOR)
            ax.plot([x], [y], marker=st["marker"], ms=MS, mew=MEW, mec=col,
                    mfc=(col if ok else "white"), ls="none", zorder=5)
        if iqr:
            band = _band(pts)
            if band is not None:
                lo = [y - (b[0] - p0["p50"]) for y, b in zip(ys, band)]
                hi = [(b[1] - p0["p50"]) - y for y, b in zip(ys, band)]
                ax.errorbar(xs, ys, yerr=[lo, hi], fmt="none", ecolor=col,
                            elinewidth=IQR_LW, capsize=IQR_CAP, capthick=IQR_LW, zorder=3)
        hs.append(Line2D([], [], color=col, ls=st["ls"], marker=st["marker"], ms=MS, lw=LW_MAIN,
                         label=("same CHA (K=2048)" if k == 2048 else f"same sets, K={k}")))
    ax.set_xlim(*X_FIXED)
    ax.xaxis.set_major_locator(MaxNLocator(nbins=5, integer=True))
    ax.yaxis.set_major_locator(MaxNLocator(nbins=4))
    set_delta_ylim(ax)
    if demo:
        ax.text(0.5, 0.5, DEMO_WATERMARK, transform=ax.transAxes, fontsize=FS_ANNOT,
                color="#d03b3b", ha="center", va="center", rotation=12, alpha=0.8, zorder=7)
    frame_axes(ax)
    tag = f"{ROW_LABEL[row]} · lookup.host · base {base:.0f} ns"
    leg = ax.legend(handles=(hs if with_legend else []), loc="upper left", ncol=1, title=tag,
                    **dict(LEGEND_KW_TIGHT, handlelength=1.6))
    leg.get_title().set_fontsize(FS_ANNOT)
    leg.get_title().set_color(INK)
    leg._legend_box.align = "left"
    leg.set_zorder(10)
    fit_left_margin(fig, ax)
    fit_bottom_margin(fig, ax)
    stem = stem_for(f"ksweep_{row}", ctl=False, quick=quick) + ("_iqr" if iqr else "")
    os.makedirs(out_dir, exist_ok=True)
    fig.savefig(os.path.join(out_dir, stem + ".pdf"))
    fig.savefig(os.path.join(out_dir, stem + ".png"), dpi=300)
    save_annotated(fig, ax, os.path.join(out_dir, stem + "_annotated.png"),
                   title=f"ldir_sf_busy — K dose, {ROW_LABEL[row]} probe, lookup.host pressure",
                   note="x: pressure achieved BW (GB/s). y: Δ p50 vs rung 0. lines: same_set(K) "
                        "for K = 512/128/32 plus same-CHA (K=2048) reference; hollow: G1 failed. "
                        "Spec §7.5, §12.")
    plt.close(fig)
    return stem


def print_mix_residuals(rows, campaign):
    """ds §5.3's verdict table, from the frozen summary (same model as the figure). [C217]"""
    rows = select_rows(rows, ctl=False, campaign=campaign,
                       ring=RING_LINES["13"], drop_mix=False)
    found = 0
    for row in ROWS:
        for sf in SFS:
            groups = lines_for(rows, row, sf, MAIN_K)
            for rel in RELS:
                mix = [groups[k] for k in groups
                       if k[0] == "mix" and k[1] == rel]
                if not mix:
                    continue
                pts = sorted(mix[0], key=lambda p: p["rung"])
                p0 = next((p for p in pts if p["rung"] == 0), None)
                if p0 is None:
                    continue
                px, py, nskip = additive_prediction(groups, rel, pts)
                found += 1
                print("\n%s / %s / mix / %s   (rung-0 base %.2f ns)"
                      % (row, sf, rel, p0["p50"]))
                if px is None:
                    print("  no additive prediction: a PURE line is missing "
                          "from this panel")
                    continue
                pred = dict(zip(px, py))
                print("  %6s %10s %10s %10s %10s %10s %8s"
                      % ("rung", "x GB/s", "host GB/s", "dev GB/s",
                         "measured", "additive", "residual"))
                worst, top = 0.0, None
                for p in pts:
                    x = p["bps"] / 1e9
                    dm = p["p50"] - p0["p50"]
                    pa = pred.get(x)
                    bh = (p["bps_host"] or 0.0) / 1e9
                    bd = (p["bps_dev"] or 0.0) / 1e9
                    if pa is None:
                        print("  %6d %10.3f %10.3f %10.3f %10.2f %10s %8s"
                              % (p["rung"], x, bh, bd, dm, "-", "-"))
                        continue
                    r = dm - pa
                    print("  %6d %10.3f %10.3f %10.3f %10.2f %10.2f %+8.2f"
                          % (p["rung"], x, bh, bd, dm, pa, r))
                    if abs(r) > abs(worst):
                        worst = r
                    if p["rung"] > 0:
                        top = r
                if nskip:
                    print("  (%d point(s) had no prediction: outside a pure "
                          "line's measured range, never extrapolated)" % nskip)
                verdict = ("additive" if abs(worst) <= RESID_NS
                           else "cross_cost" if (top or 0) > 10.0
                           else "cross_saving" if (top or 0) < -10.0
                           else "between: |residual| over %.0f ns but the top "
                                "rung is inside +-10" % RESID_NS)
                print("  worst residual %+.2f ns, top rung %+.2f ns  ->  %s"
                      % (worst, top if top is not None else float("nan"),
                         verdict))
                print("  (ds §5.3: additive = every |residual| <= %.0f ns; "
                      "cross_cost / cross_saving need the top rung past "
                      "+-10 ns AND monotone in x -- read the column, the "
                      "script does not judge monotonicity)" % RESID_NS)
    if not found:
        print("no `mix` line in this selection")
        return 1
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iqr", action="store_true", help="p25/p75 I-bar on every point")
    ap.add_argument("--row", choices=ROWS)
    ap.add_argument("--sf", choices=SFS)
    ap.add_argument("--demo", action="store_true", help="synthetic, watermarked layout preview")
    ap.add_argument("--out", help="output directory (default: this figure dir; REQUIRED with --demo)")
    ap.add_argument("--data", default=DATA_CSV)
    ap.add_argument("--k-sweep", action="store_true",
                    help="the K dose figure (lookup.host, same_set K=512/128/32 + same) instead of the matrix")
    ap.add_argument("--preview", action="store_true",
                    help="also render the merged 2x2 sheet (sfb_preview) and the "
                         "12-panel contact sheet (sfb_preview_full)")
    ap.add_argument("--pair-panels", action="store_true", dest="pair_panels",
                    help="write the merged 2x2's FOUR PANELS as four separate "
                         "files under " + PAIR_PANEL_DIR + "/, so "
                         "LaTeX tiles them (that directory's caption.tex) "
                         "instead of matplotlib")
    ap.add_argument("--path-panels", choices=("1", "3", "both"),
                    dest="path_panels",
                    help="write the copy-ready two-panel Figure 5 groups into "
                         "sfb_4_figs/: each path gets one merged Lookup PDF "
                         "and one merged Alloc PDF")
    ap.add_argument("--tor-witness", choices=("off", "on"), default="off",
                    dest="tor_witness",
                    help="the TOR-residency witness line on the four "
                         "sfb_4_figs panels (work order F6).  DEFAULT off: see "
                         "log.md 2026-09-02 -- the specified counter is a class "
                         "average and its check FAILS.  `on` draws the dashed "
                         "line on the probe's own y axis and adds ONE key "
                         "entry naming the channel.  tor_witness_preview/ is "
                         "written either way, and there the witness gets its "
                         "OWN right-hand axis.")
    ap.add_argument("--no-tor-preview", action="store_false",
                    dest="tor_preview", default=True,
                    help="skip tor_witness_preview/ (the eight per-row panels)")
    ap.add_argument("--panel-canvas", choices=("design", "half"), default="design",
                    dest="panel_canvas",
                    help="the canvas --pair-panels draws on: `design` (default) "
                         "is 6.6 x 3.55 in with PER-CURVE keys, the version in "
                         "eamples/ and a figure* float; `half` is 1.634 x 1.30 in "
                         "at true print size with two-entry keys, the 2026-08-27 "
                         "one-column version")
    ap.add_argument("--no-end-labels", action="store_true", dest="no_end_labels",
                    help="drop the per-line delta numbers from the 12-panel "
                         "contact sheet (the merged 2x2 has carried none since "
                         "2026-08-27; its values are in " + POINTS_CSV + ")")
    ap.add_argument("--rrq-ctl", action="store_true", dest="rrq_ctl",
                    help="draw the press_site=xsock path control (orange) instead of figure A")
    ap.add_argument("--ring", choices=sorted(RING_LINES), default="10",
                    help="device-row ring geometry: 10 = 1024 lines, inside "
                         "the DCOH (default); 13 = 8192, the pre-2026-08-26 "
                         "runs.  Affects interD_c / interCD_c only")
    ap.add_argument("--campaign", choices=CAMPAIGNS, default="normal",
                    help="which campaign_kind to draw; `quick` prefixes demo_ and skips sub_fig/")
    ap.add_argument("--mixture", nargs="?", const=MIX_CSV, default=None, metavar="CSV",
                    help="add the mixture-plan row (ds 2026-08-26-mixture-pressure §4.2) "
                         "under the merged 2x2; CSV defaults to data/summary_mixture.csv")
    ap.add_argument("--mix-residuals", action="store_true", dest="mix_residuals",
                    help="print the mixture line's verdict table (measured "
                         "delta, additive prediction, residual, per rung and "
                         "cha_rel) and exit -- ds §5.3's `additive` / "
                         "`cross_cost` / `cross_saving` are read off it")
    a = ap.parse_args()

    if a.mix_residuals:
        raise SystemExit(print_mix_residuals(read_rows(a.data), a.campaign))

    if a.demo:
        if not a.out or os.path.abspath(a.out).startswith(HERE):
            raise SystemExit("--demo needs --out OUTSIDE the figure directory")
        rows = synth_rows(a.campaign, RING_LINES[a.ring])
    else:
        rows = read_rows(a.data)
    out_dir = a.out or HERE
    quick = a.campaign == "quick"

    if a.k_sweep and a.rrq_ctl:
        # The K dose figure is lookup.host on the home socket by definition
        # (ds §7.5); there is no xsock version of it to draw.
        raise SystemExit("--k-sweep and --rrq-ctl are different figures")

    global PAIR_YLIM
    want_ring = RING_LINES[a.ring]
    PAIR_YLIM = PAIR_YLIM_BY_RING[want_ring]
    rows = select_rows(rows, ctl=a.rrq_ctl, campaign=a.campaign, ring=want_ring)
    if not rows:
        raise SystemExit(
            "no rows with press_site=%s, campaign_kind=%s and ring %s in %s -- "
            "that selection has not been run" %
            (CTL_SITE if a.rrq_ctl else "home", a.campaign, want_ring, a.data))

    apply_paper_rc()
    if a.pair_panels:
        # --pair-panels writes the four panel files and nothing else. [C218]
        print("\n".join(draw_pair_panel_files(rows, iqr=a.iqr, demo=a.demo,
                                              out_dir=out_dir, ctl=a.rrq_ctl,
                                              quick=quick,
                                              canvas=a.panel_canvas)))
        return 0
    if a.path_panels:
        paths = ("1", "3") if a.path_panels == "both" else (a.path_panels,)
        if a.demo or a.rrq_ctl or quick:
            raise SystemExit("--path-panels writes only the normal paper data")
        print("\n".join(draw_paper_path_panel_files(
            rows, paths=paths, iqr=a.iqr, out_dir=out_dir,
            witness=(a.tor_witness != "off"),
            preview=a.tor_preview)))
        return 0
    key = legend_key_handles(rows, ctl=a.rrq_ctl)
    made = []
    if a.preview and not a.k_sweep and not a.row and not a.sf:
        # Figure A gets both sheets; the xsock control gets the contact sheet only. [C219]
        if not a.rrq_ctl:
            made.append(draw_preview_pairs(rows, iqr=a.iqr, demo=a.demo,
                                           out_dir=out_dir, quick=quick,
                                           mixture=(read_mixture_rows(a.mixture)
                                                    if a.mixture else None)))
        made.append(draw_preview(rows, iqr=a.iqr, demo=a.demo, out_dir=out_dir,
                                 ctl=a.rrq_ctl, quick=quick,
                                 end_labels=not a.no_end_labels,
                                 name=("preview" if a.rrq_ctl else "preview_full")))
    for row in ([a.row] if a.row else ROWS):
        if a.k_sweep:
            st = draw_k_sweep(rows, row, iqr=a.iqr, demo=a.demo, out_dir=out_dir,
                              with_legend=(row == "intraC"), quick=quick)
            if st:
                made.append(st)
            continue
        for sf in ([a.sf] if a.sf else SFS):
            made.append(draw_panel(rows, row, sf, iqr=a.iqr, demo=a.demo,
                                   out_dir=out_dir, ctl=a.rrq_ctl, quick=quick,
                                   key=(key if (row, sf) == KEY_PANEL else None)))
    print("\n".join(made))


if __name__ == "__main__":
    main()
