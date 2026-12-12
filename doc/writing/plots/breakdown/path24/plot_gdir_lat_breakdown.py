#!/usr/bin/env python3
"""breakdown_resid_p24 - Path 2 / Path 4 with the residual drawn on the bar.

The data half of the Path 2 / Path 4 latency breakdown, and its RESEARCH cut
(the twin of ../path13/plot_path1_breakdown.py).
  * Data: the bars (load_bars, _read_segments, _read_nt_bars), the shared
    BUCKET table (name, colour, hatch, digit ink), the author's hypothesis
    chains (load_hypothesis / apply_hypothesis) and the TOR residencies
    (TOR_RES).  path2/breakdown/render_gdir_breakdown.py imports these to draw
    the PAPER cut (breakdown_resid_p2).
  * Drawing: draw() renders `research` (model carried out to the measurement:
    red residual block, measured tick, end label, nested-TOR marks) and the
    older `paper` style of this module (set_style).

data/ is a copy of path2/breakdown's freeze plus this directory's own RdCurr
freeze; nothing is re-measured here.

Usage:  python3 plot_gdir_lat_breakdown.py [C1]
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.font_manager import FontProperties
from matplotlib.patches import Patch
from matplotlib.textpath import TextPath

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[4]

# frame / grid / legend furniture is shared by every paper figure — spec in
# doc/writing/plots/PLOT_STYLE.md, code in doc/writing/plots/paperstyle.py
sys.path.insert(0, str(HERE.parents[1]))
sys.path.insert(0, str(HERE.parent))
from partial_writes.integrate import add_path_bars, candidate_gap
from host_ntw.integrate import update_bars as update_host_ntw
from paperstyle import (WRITE_ABBREVIATIONS, INK, LEGEND_KW, frame_axes, ink_overflow,  # noqa: E402
                        FIG_W_DESIGN, FIG_H_PAIR,
                        FS_D_TICK, FS_D_X_AXIS, FS_D_LEGEND, FS_D_INPLOT,
                        FS_D_ANNOT)
DATA = HERE / "data" / "i_segments.csv"
DATA_W = HERE / "data" / "i_write_segments.csv"      # the four write bars
# The two RdCurr read bars: this directory's own freeze (June sweep). [C2]
DATA_NC = HERE / "data" / "rdcurr_segments.csv"
FRAME = {"S1.S1_R": "host TSC", "S1.CXL_R-shared": "device clock",
         "S0.S1_R": "host TSC", "S0.CXL_R-shared": "device clock",
         "S1.S1_W": "host TSC", "S0.S1_W": "host TSC",
         # the RdOwn read bars (user 2026-09-03)
         "S1.CXL_R-owned": "device clock", "S0.CXL_R-owned": "device clock",
         # the RdCurr read bars (user 2026-09-07)
         "S1.CXL_R-nc": "device clock", "S0.CXL_R-nc": "device clock"}
# D8c (2026-09-02): three device write corners per path, one per D2H opcode.
for _home in ("S1", "S0"):
    for _hint in ("nc_push", "nc", "owned"):
        FRAME[f"{_home}.CXL_W-{_hint}"] = "device clock"
SOURCE_RUN = "cacheline_state_lat_20260615_new_s_construction"

# Palette: one family for the whole paper, shared with path1/breakdown. [C3]
INK2 = "#52514e"
MUTED = "#898781"
BASE = "#c3c2b7"

BUCKET = {
    # key: (label for legend, fill, hatch, text-ink-on-fill)
    "frame":  ("CoreStall", "#eceae4", "//", INK2),
    "fe":     ("L1/L2Lkup", "#eceae4", None, INK2),
    "upi":    ("UPICross", "#d0784c", None, "white"),
    # The 22 ns segment is a request-class CHA visit: TORPipe (renamed 2026-09-01). [C4]
    "tor":    ("TORPipe", "#75327f", None, "white"),
    # LDirLkup: strip-only, under the first half of the TOR insertion visit. [C5]
    "uncore": ("LDirLkup", "#2a9d67", None, "white"),
    # RDirLkup: the second visit's lookup on a Path-4 bar (far home). [C6]
    "rdir":   ("RDirLkup", "#e380a9", None, "white"),
    # The two device-internal segments: HMC lookup (120) and install (127). [C7]
    "hmc_rd": ("HMCMiss", "#003b75", None, "white"),
    "hmc_fill": ("DevOp", "#6c56b2", None, "white"),
    # DevOp: the device-side tail of a push write. [C8]
    "push":   ("DevOp", "#6c56b2", None, "white"),
    # the CXL crossing takes the DARK warm slot: it is the dominant leg of
    # both device bars, and a dark block is what says so.
    "link":   ("CXLCross", "#7f2117", None, "white"),
    # GDirLkup: the home's DRAM read on an SF miss (drawn in the bar here). [C9]
    "gdir":   ("GDirLkup", "#59554a", None, "white"),
    # Own: the ownership grant (canon 18), write bars only. [C10]
    "own":    ("Own", "#75327f", None, "white"),
    # The segments only WOWrInvF / RdOwnNoData write bars draw (same as the twin). [C11]
    "mem_wr":      ("GDirUpd", "#29261f", None, "white"),
    # HMC Install: the device installs the line, sends no data (canon 85). [C12]
    "hmc_install": ("DevOp", "#6c56b2", None, "white"),
    # The NC hypothesis buckets (2026-09-04, this directory only). [C13]
    "hmc_miss":    ("HMCMiss", "#003b75", None, "white"),
    "data_fwd":    ("Routing", "#00949b", None, "white"),
    # comp: a CHA's completion pass after the response it waited for. [C14]
    "comp":        ("Routing", "#00949b", None, "white"),
    "extcmp":      ("DevOp", "#6c56b2", None, "white"),
}
# Hatch ink per bucket, where it is not the family's white. [C15]
HATCH_INK = {}

# The residual mark: white fill + red hatch + red edge, on every bar. [C16]
RESID_INK = "#d03b3b"
RESID_HATCH = {"over": "///", "under": "..."}
RESID_LW = 1.2          # design canvas, i.e. 0.6 pt printed

# The TOR residency, drawn as a span from the first TOR insertion's midpoint. [C17]
RES_INK = "#000000"
# Residency line weight and cap size (grown 2026-09-05 night). [C18]
RES_LW = 2.6            # design canvas, i.e. 1.3 pt printed
RES_CAP = 0.062         # rows, half the end cap
# The other socket's entry: a dashed line, stacked above the bar. [C19]
RES_CAP2 = 0.032        # rows, half the end cap on a two-level row
# RES_GAP2: daylight under level 1's cap and between the two caps. [C20]
RES_GAP2 = 0.015
RES_OFF1 = RES_GAP2 + RES_CAP2                  # level 1: the secondary entry
RES_OFF2 = RES_OFF1 + 2 * RES_CAP2 + RES_GAP2   # level 2: the requester's
RES_LW2 = 2.6           # the nested marks' stroke; see PAPER_STYLE
RES_DASH = (4.0, 2.5)   # points on the design canvas; ~2 / 1.25 pt printed
# RES_OFF = RES_CAP + STRIP_GAP: the cap sits as far off the bar as a strip. [C21]
RES_OFF = 0.077         # rows, the line's height above the bar's top edge
# The legend: one artist, ncol 3, three rows (measured). [C22]
LEGEND_ORDER = ["tor", "uncore", "rdir", "push", "gdir", "upi", "link", "own",
                "hmc_miss", "hmc_fill", "mem_wr", "hmc_install",
                "comp", "data_fwd", "extcmp"]

# Buckets taken OUT of the figure: out of the legend, the bar and the total. [C23]
DROPPED = ("frame", "fe")

# The RdOwnNoData bar (withdrawn 2026-09-03, back 2026-09-09). [C24]
DROPPED_OPCODES = ()
# RdOwnNoData back on both cuts (2026-09-09). [C25]


def dropped_opcodes():
    """The opcodes THIS cut leaves out.  The paper cut dropped RdOwnNoData
    from 2026-09-03 to 2026-09-09 (DROPPED_OPCODES); the research cut never
    obeys the tuple -- it is the audit sheet and draws every priced bar.  Both
    draw everything now; the switch stays for the next bar the paper drops."""
    return () if STYLE == "research" else DROPPED_OPCODES

# The Own segment is withdrawn from this figure (2026-09-04). [C26]
DROPPED_BUCKETS = ("own",)

# WOWrInvF bars are not split: one block at the measured length. [C27]
UNEXPLAINED_OPCODES = ()
UNEXPLAINED_TEXT = "unexplained"
UNEXPLAINED_FILL = BASE

# The host NON-TEMPORAL write bars (2026-09-04): a measurement, no model. [C28]
NT_CSV = HERE / "data" / "nt_bars.csv"

# The y tick's second line: display names for the D2H opcodes. [C29]
OPCODE_DISPLAY = {"RdShared": "RdS", "RdOwn": "RdO", "RdCurr": "RdC",
                  "RdOwnNoData": "RdOND",
                  "WrInv": WRITE_ABBREVIATIONS["WrInv"], "WOWrInv": WRITE_ABBREVIATIONS["WOWrInv"],
                  "ItoMWr": WRITE_ABBREVIATIONS["ItoMWr"], "WOWrInvF": WRITE_ABBREVIATIONS["WOWrInvF"], "NTW": "NT W", "NTWF": "NTWF"}


def label(b):
    """The bar's name as the figure, the CSV and the audit table spell it. [C30]"""
    return b["bar"]


def _read_segments(path, kind):
    bars, order = {}, []
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            # see DROPPED_OPCODES.  Only the write CSV carries an `opcode`
            # column; a read bar's opcode rides in `bar` and is never dropped.
            if r.get("opcode") in dropped_opcodes():
                continue
            if r["bar"] not in bars:
                order.append(r["bar"])
                # A read bar's name is '<requester>' or '<requester> <opcode>'. [C31]
                req, _, rop = r["bar"].partition(" ")
                bars[r["bar"]] = dict(
                    name=r["requester"] if kind == "W" else req,
                    kind=kind,
                    opcode=r["opcode"] if kind == "W" else (rop or "R"),
                    bar=r["bar"],
                    path=int(r["path"]), corner=r["corner"],
                    frame=FRAME[r["corner"]], segs=[],
                    model=float(r["model"]), meas=float(r["measured"]),
                    resid=float(r["residual"]),
                    meas_full=float(r["measured_full"]),
                    dropped_ns=float(r["dropped_ns"]))
            assert r["parallel"] == "0", \
                f"{r['bar']}: every strip on this figure is derived, not frozen"
            if r["bucket"] in DROPPED_BUCKETS:
                # A DROPPED_BUCKETS segment leaves the bar and the model. [C32]
                b = bars[r["bar"]]
                b["model"] -= float(r["ns"])
                b["resid"] = b["model"] - b["meas"]
                b["dropped_buckets"] = b.get("dropped_buckets", []) + \
                    [(r["bucket"], float(r["ns"]))]
                continue
            bars[r["bar"]]["segs"].append((r["bucket"], float(r["ns"])))
    return [bars[n] for n in order]


# The author's hypothesis chains (2026-09-04): every device bar draws them. [C33]
HYP_CSV = HERE.parent / "hypothesis_segments.csv"


# HMC lookup 120 and miss 80 are drawn as one block (2026-09-05). [C34]
def _merge_hmc_head(d):
    crit = d["crit"]
    if len(crit) < 2 or crit[0][0] != "hmc_rd" or crit[1][0] != "hmc_miss":
        return
    d["crit"] = [("hmc_miss", crit[0][1] + crit[1][1])] + crit[2:]

    def shift(i):
        return 1 if i <= 2 else i - 1

    if d.get("fork_after"):
        d["fork_after"] = shift(d["fork_after"])
    d["under"] = [(shift(i), b, ns) for i, b, ns in d["under"]]
    d["beside"] = [(shift(i), b, ns) for i, b, ns in d.get("beside", [])]
    if "hidden_groups" in d:
        d["hidden_groups"] = [(shift(f), legs) for f, legs in d["hidden_groups"]]


# The 200 ns HMC head is off the paper cut (2026-09-06). [C35]
def _drop_hmc_head(d):
    crit = d["crit"]
    if not crit or crit[0][0] != "hmc_miss":
        d["head_ns"] = 0.0
        return
    d["head_ns"] = crit[0][1]
    d["crit"] = crit[1:]

    def shift(i):
        assert i >= 2, (
            f"a stored index points at the HMC head ({i}); it cannot survive "
            f"the paper cut's drop -- re-key the row in "
            f"../hypothesis_segments.csv")
        return i - 1

    if d.get("fork_after"):
        d["fork_after"] = shift(d["fork_after"])
    d["under"] = [(shift(i), b, ns) for i, b, ns in d["under"]]
    d["beside"] = [(shift(i), b, ns) for i, b, ns in d.get("beside", [])]
    if "hidden_groups" in d:
        d["hidden_groups"] = [(shift(f), legs) for f, legs in d["hidden_groups"]]


def load_hypothesis(paths):
    """{(bar, path): {"crit", "hidden", "hidden_groups", "fork_after", "corner"}}
    from ../hypothesis_segments.csv. [C36]
    """
    out = {}
    with open(HYP_CSV, newline="") as fh:
        for r in csv.DictReader(fh):
            if int(r["path"]) not in paths:
                continue
            # a bar this cut does not draw (see dropped_opcodes) must not
            # leave a hypothesis row behind for the `missing` assert below
            if r["bar"].split()[-1] in dropped_opcodes():
                continue
            d = out.setdefault((r["bar"], int(r["path"])), dict(
                crit=[], hidden=[], hidden_groups=[], under=[],
                beside=[], beside_hidden=[],
                fork_after=None, corner=r["corner"]))
            leg = (r["bucket"], float(r["ns"]))
            if r["branch"] == "under":
                # A sub-strip over the second half of segment `fork_after`. [C37]
                assert r["fork_after"], f"{r['bar']}: an under row needs fork_after"
                d["under"].append((int(r["fork_after"]), r["bucket"], float(r["ns"])))
                continue
            if r["branch"] in ("beside", "beside_hidden"):
                # A leg drawn beside another (beside / beside_hidden). [C38]
                assert r["fork_after"], f"{r['bar']}: a {r['branch']} row needs fork_after"
                d[r["branch"]].append((int(r["fork_after"]), r["bucket"], float(r["ns"])))
                continue
            if r["branch"] == "hidden":
                assert r["fork_after"], \
                    f"{r['bar']}: a hidden row needs its own fork_after"
                fork = int(r["fork_after"])
                if d["hidden_groups"] and d["hidden_groups"][-1][0] == fork:
                    d["hidden_groups"][-1][1].append(leg)
                else:
                    d["hidden_groups"].append((fork, [leg]))
                if d["fork_after"] is None:
                    d["fork_after"] = fork
            d[r["branch"]].append(leg)
    for d in out.values():
        _merge_hmc_head(d)
        d["head_ns"] = 0.0
        if STYLE == "paper":
            _drop_hmc_head(d)
    return out


def apply_hypothesis(bars, paths):
    """Swap the hypothesis chain into every bar of `bars` the file names."""
    hyp = load_hypothesis(paths)
    seen = set()
    for b in bars:
        h = hyp.get((b["bar"], b["path"]))
        if h is None:
            continue
        seen.add((b["bar"], b["path"]))
        assert h["corner"] == b["corner"], (b["bar"], h["corner"], b["corner"])
        if h["hidden"]:
            b["hidden"] = list(h["hidden"])
            b["hidden_groups"] = [(f, list(legs)) for f, legs in h["hidden_groups"]]
            b["fork_after"] = h["fork_after"]
        if h["under"]:
            b["under"] = list(h["under"])
        if h["beside"]:
            b["beside"] = list(h["beside"])
        if h["beside_hidden"]:
            b["beside_hidden"] = list(h["beside_hidden"])
        b["segs"] = list(h["crit"])
        b["model"] = sum(ns for _, ns in b["segs"])
        # THE PAPER CUT'S DROPPED HMC HEAD COMES OFF BOTH SIDES (see
        # _drop_hmc_head): 0 on the research cut and on every bar with no head.
        if h["head_ns"]:
            b["dropped_ns"] = b.get("dropped_ns", 0.0) + h["head_ns"]
            b["meas"] = b["meas"] - h["head_ns"]
        b["resid"] = b["model"] - b["meas"]     # the CSV's sign, as elsewhere
        b["presplit"] = True
        b["hyp"] = True
        # AN NT BAR ARRIVES WITH no_model (it has no frozen model); the chain
        # gives it one, so from here on it is an ordinary split bar.
        b["no_model"] = False
    missing = set(hyp) - seen
    assert not missing, f"hypothesis rows for bars this render does not draw: {missing}"


# Round trips are drawn as two one-way legs (2026-09-03). [C39]
ROUND_TRIPS = ("link", "upi")
DEVICE_TAIL = ("hmc_fill", "hmc_install", "push", "mem_wr")


def split_round_trips(segs):
    out, owed = [], []
    for k, ns in segs:
        if k in DEVICE_TAIL or (k == "link" and owed):
            while owed:
                out.append(owed.pop())
        if k in ROUND_TRIPS:
            out.append((k, ns / 2.0))
            owed.append((k, ns / 2.0))
        else:
            out.append((k, ns))
    while owed:
        out.append(owed.pop())
    assert abs(sum(n for _, n in out) - sum(n for _, n in segs)) < 1e-9
    return out


# NT_DROP_NS: the core-side entry cost the NT bars drop (25 ns). [C40]
NT_DROP_NS = 25.0


def _read_nt_bars():
    """The two host NON-TEMPORAL write bars -- a measurement, no model. [C41]"""
    if not NT_CSV.exists():
        return []
    out = []
    with open(NT_CSV, newline="") as fh:
        for r in csv.DictReader(fh):
            out.append(dict(name=r["requester"], kind="W", opcode=r["opcode"],
                            bar=r["bar"], path=int(r["path"]),
                            corner=r["corner"], frame=r["frame"], segs=[],
                            par=[], model=0.0, no_model=True,
                            # The NT bars drop the same 25 ns the other host bars drop. [C42]
                            meas=float(r["measured"]) - NT_DROP_NS,
                            resid=0.0, dropped_ns=NT_DROP_NS,
                            meas_full=float(r["measured"]),
                            source_run=r["run"],
                            nt_res_ns=float(r["tor_res_ns"]),
                            nt_res_at=r["tor_res_at"],
                            # The other socket's entry (2026-09-05). [C43]
                            nested_res_ns=(float(r["nested_res_ns"])
                                           if r.get("nested_res_ns") else None),
                            nested_res_at=r.get("nested_res_at", ""),
                            # The Path-4 far home's two entries, separately (RRQ, WBQ). [C44]
                            nested_rrq_ns=(float(r["nested_rrq_ns"])
                                           if r.get("nested_rrq_ns") else None),
                            nested_wbq_ns=(float(r["nested_wbq_ns"])
                                           if r.get("nested_wbq_ns") else None),
                            nested_ins=r.get("nested_ins_per_op", ""),
                            nested_run=r.get("nested_run", "")))
    return out


def load_bars(paths=(2, 4)):
    """The bars, in drawing order (first is drawn on top). [C45]"""
    reads = _read_segments(DATA, "R")
    # The RdCurr bars come from their own freeze (DATA_NC). [C46]
    reads += _read_segments(DATA_NC, "R") if DATA_NC.exists() else []
    writes = _read_segments(DATA_W, "W")
    key = {}
    for i, b in enumerate(reads):
        key.setdefault(b["name"], i)
    out = reads + writes + _read_nt_bars()
    # The order inside one requester: reads first, WOWrInvF last. [C47]
    OPCODE_RANK = {"R": 0, "RdShared": 0, "RdCurr": 1, "RdOwn": 2,
                   "RdOwnNoData": 3,
                   "W": 4, "NTW": 5, "ItoMWr": 6, "WOWrInvF": 7}
    out.sort(key=lambda b: (b["path"], key[b["name"]],
                            OPCODE_RANK[b["opcode"]]))
    out = [b for b in out if b["path"] in paths]
    # THE HYPOTHESIS (2026-09-04): the WOWrInvF bars take the author's chain
    # before the sum check, so the check tests the chain too.
    apply_hypothesis(out, paths)
    for b in out:
        assert sum(ns for _, ns in b["segs"]) == b["model"], \
            f"{b['name']}: segments do not sum to the frozen model total"
        if b.get("no_model"):
            assert not b["segs"], f"{b['bar']}: a no-model bar has segments"
            continue                       # no visits, hence no strips
        # One lookup strip per CHA visit, over the segment's first half. [C48]
        b["par"] = [(("uncore" if j == 0 else "rdir"), ns)
                    for j, ns in enumerate(ns for k, ns in b["segs"]
                                           if k == "tor")]
        # The NT bars' second visit keeps its strip. [C49]
    assert [b["path"] for b in out] == sorted(b["path"] for b in out), \
        "the bars must be ordered Path 2 before Path 4"
    for b in out:
        if not b.get("presplit"):        # the hypothesis legs are one-way already
            b["segs"] = split_round_trips(b["segs"])      # see split_round_trips
    # lo63 NC / NCP on the research cut only (author 2026-09-11: preview
    # "删掉nc和ncp，恢复上次的commit图的样式"; research_plot "不做更改").
    return (update_host_ntw(add_path_bars(out, paths, STYLE, regime_dict=False),
                            regime_dict=False)
            if STYLE == "research" else out)


# The single-column plot box: 6.6 x 3.55 in. [C50]
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
# The canvas is frozen on every paper render; the combined preview grows. [C51]
ROW_IN = 0.578
# The pitch a frozen canvas leaves for each bar count, MEASURED, and asserted
# so a margin edit cannot move one silently.
ROW_PITCH_IN = {4: 0.578, 6: 0.406, 7: 0.353}   # 7: measured 2026-09-03 (RdOwn bar)
ROW_TOL_IN = 0.012

# Paper renders' height is the float's (PAPER_H_IN). [C52]
PAPER_H_IN = {"paper": {2: 6.4277, 4: 6.3596},
              "research": {2: 7.6277, 4: 8.1596}}
# Paper renders' pitch per path on the float-derived canvas. [C53]
PAPER_ROW_IN = {'research': {2: 0.478, 4: 0.516}, 'paper': {2: 0.585, 4: 0.578}}

# HEADROOM: the empty rows the legend sits in, above the top bar. [C54]
HEADROOM = 2.00
# HEADROOM_BASE moves with HEADROOM so the combined canvas stays. [C55]
HEADROOM_BASE = 0.80
# Bar thickness in rows (0.70, the twin's value). [C56]
BAR_H = 0.57
# The strip stack: level count, thickness and gap, in rows. [C57]
STRIP_H, STRIP_GAP = 0.070, 0.011
# Strip size history (the two-level residency stack needs daylight). [C58]
N_STRIP = 3


def _check_strip_stack():
    """What the strip stack has to leave is the residency mark (asserted). [C59]"""
    assert N_STRIP * (STRIP_GAP + STRIP_H) <= 1 - BAR_H - 0.10, (
        f"strip stack {N_STRIP * (STRIP_GAP + STRIP_H):.3f} rows does not fit "
        f"the {1 - BAR_H:.3f}-row gap between two bars with 0.10 rows to spare "
        f"-- thin the strips or thin BAR_H.  (The RESIDENCY mark is checked "
        f"separately, against the band the render MEASURES: see N_BAND.)")


_check_strip_stack()


# Type sizes (design canvas). [C60]
TS_SEG = FS_D_ANNOT    # value inside a segment
# The end label: measured total, residual and TOR residency. [C61]
TS_END = TS_SEG
# END_PAD_NS 6 -> 4 (measured, 2026-09-03). [C62]
END_PAD_NS = 4.0       # daylight between the tick (or the block) and the label

# The TOR residency in the end label; Path 4 has two. [C63]
TOR_RES_CSV = HERE / "data/tor_residency.csv"


def _load_tor_res(path):
    """{bar: ((ns, ...), 'class @ CHA')} -- the halves the figure may draw. [C64]"""
    out, run = {}, ""
    if not path.exists():
        return out, run
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            far = r["class_home"] != ""
            req = float(r["R_req_ns"]) if r["instrument_ok_req"] == "1" else None
            home = float(r["R_home_ns"]) if r["instrument_ok_home"] == "1" else None
            if req is None and not far:
                continue
            vals = (req, home) if far else (req,)
            # The requester's own socket (on Path 4 not the line's home). [C65]
            where = f'{r["class_req"]} @{r["socket_req"]}{r["cha"]}'
            if far:
                where += f' | {r["class_home"]} @{r["socket_home"]}{r["cha"]}'
            out[r["bar"]] = (vals, where)
            # a supplement run's bar names its own run (2026-09-16, RdCurr)
            if r.get("run_dir"):
                TOR_RES_RUNS[r["bar"]] = r["run_dir"]
    prov = path.parent / "provenance_tor.json"
    if prov.exists():
        run = json.loads(prov.read_text()).get("run_dir", "")
    return out, run


TOR_RES_RUNS = {}   # {bar: run_dir}, filled by _load_tor_res
TOR_RES, TOR_RES_RUN = _load_tor_res(TOR_RES_CSV)


def tor_res_text(bar):
    """' [65]' / ' [165/100]' (requester/home) / '' when unmeasured; a missing
    half prints as an en dash.  BRACKETS, NOT "TOR": the word cost 0.2 in and
    put the Path-2 IntraC label 0.121 in under the legend (measured); the
    caption defines the bracket."""
    if bar not in TOR_RES:
        return ""
    vals = TOR_RES[bar][0]
    return " [" + "/".join("\u2013" if v is None else f"{v:.0f}" for v in vals) + "]"

def _tor_res_cols(bar):
    """(requester_ns, home_ns) as RAW floats for the frozen CSV -- the rendered
    tor_res_ns column rounds and packs a pair into one string, which is fine to
    read but not to compute on.  Empty where the half is not drawn."""
    if bar not in TOR_RES:
        return ("", "")
    v = TOR_RES[bar][0]
    fmt = lambda x: "" if x is None else f"{x:.1f}"
    return (fmt(v[0]), fmt(v[1]) if len(v) > 1 else "")

TS_X_TICK = FS_D_TICK      # x tick labels
# y tick size (measured, same as the twin). [C66]
TS_Y_TICK = FS_D_TICK      # y tick labels (the topology names + the opcode)
TS_AXIS = FS_D_X_AXIS      # x axis title
# Legend size (measured history, same as the twin). [C67]
TS_LEGEND = FS_D_LEGEND
# Group names: the in-plot label size (combined preview only). [C68]
TS_GROUP = FS_D_INPLOT
TS_TITLE = 24      # annotated render only
TS_FOOT = 24

# y tick labels: two horizontal lines. [C69]
Y_LABEL_LS = 1.0

# Every segment has a label-fit minimum width. [C70]
SEG_PAD_NS = 3.0      # label ink must clear the segment edges by this much
# X_MAX: the x limit in axis ns (measured history). [C71]
X_MAX = 2000
X_TICK_MAX = 1600
# The x tick step is per cut (2026-09-08). [C72]
X_TICK_STEP = 400

# The two cuts: `research` and `paper`. [C73]
STYLE = "research"
_STYLE_KEYS = ("HEADROOM", "BAR_H", "STRIP_H", "STRIP_GAP",
               "RES_LW", "RES_CAP", "RES_OFF", "RES_CAP2", "RES_GAP2", "RES_LW2",
               "TS_SEG", "TS_Y_TICK", "TS_LEGEND", "X_MAX",
               "X_TICK_MAX", "X_TICK_STEP", "SEG_PAD_NS")
RESEARCH_STYLE = {k: globals()[k] for k in _STYLE_KEYS}
PAPER_STYLE = dict(
    # Rounds 2 and 3: the shared values are the twin's. [C74]
    HEADROOM=0.12,
    BAR_H=0.46,   # 0.50 -> 0.46, see the twin: the residency mark's band
    # Segment digits: the y tick's size; this panel is the ceiling. [C75]
    TS_SEG=FS_D_TICK,
    STRIP_H=0.106, STRIP_GAP=0.008,   # 0.116 -> 0.106, same reason
    TS_Y_TICK=FS_D_TICK,
    # Legend: one size, not a ceiling (2026-09-08). [C76]
    TS_LEGEND=FS_D_LEGEND,
    # Heavier residency line on a bigger band. [C77]
    RES_LW=2.4, RES_CAP=0.104, RES_OFF=0.12,
    # The nested marks keep a thinner stroke. [C78]
    RES_LW2=2.4, RES_CAP2=0.096, RES_GAP2=0.012,
    X_MAX=1100, X_TICK_MAX=1000, X_TICK_STEP=200,
    # SEG_PAD_NS 5 -> 3 ns. [C79]
    SEG_PAD_NS=3.0,
)



def _res_head():
    """How far the residency mark reaches above a bar's top edge, in rows.
    The ylim's headroom is measured from THIS, not from the bar."""
    return max(RES_OFF + RES_CAP, RES_OFF2 + RES_CAP2)


def set_style(style):
    """Switch the module between the two cuts (see the block above)."""
    global STYLE, RES_OFF1, RES_OFF2
    assert style in ("research", "paper"), style
    STYLE = style
    globals().update(RESEARCH_STYLE if style == "research" else PAPER_STYLE)
    RES_OFF1 = RES_GAP2 + RES_CAP2
    RES_OFF2 = RES_OFF1 + 2 * RES_CAP2 + RES_GAP2
    _check_strip_stack()


def _group_names(fig, ax, bars, ys, i, sep_y):
    """The two `Path N` names beside the dashed rule.  Split out 2026-09-02."""
    # The two group names, one on each side of the rule. [C80]
    LABEL_CLEAR_IN, BBOX_PAD_PT = 0.035, 1.0
    GROUP_X = X_MAX - 10          # data units: where the pair's right edge sits
    rend = fig.canvas.get_renderer()
    rule_px = ax.transData.transform((0, sep_y))[1]
    row_px = abs(ax.transData.transform((0, 1))[1]
                 - ax.transData.transform((0, 0))[1])
    group = []
    for txt, side, va in ((f"Path {bars[i - 1]['path']}", +1, "baseline"),
                          (f"Path {bars[i]['path']}", -1, "top")):
        t = ax.text(GROUP_X, sep_y, txt, ha="right", va=va, fontsize=TS_GROUP,
                    color=INK, zorder=6,
                    bbox=dict(facecolor="white", edgecolor="none",
                              pad=BBOX_PAD_PT))
        fig.canvas.draw()
        bb = t.get_window_extent(rend)
        pad_px = BBOX_PAD_PT * fig.dpi / 72.0
        want_px = LABEL_CLEAR_IN * fig.dpi + pad_px
        gap_px = (bb.y0 - rule_px) if side > 0 else (rule_px - bb.y1)
        y = sep_y + side * (want_px - gap_px) / row_px
        t.set_position((GROUP_X, y))
        group.append((t, txt, y))
        print(f"  group label {txt!r}: box was {gap_px / fig.dpi:+.3f} in from "
              f"the rule, moved to {want_px / fig.dpi:+.3f} in")

    # The two names are left-aligned on their shared prefix. [C81]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x0_px = min(t.get_window_extent(rend).x0 for t, _txt, _y in group)
    x0_ns = ax.transData.inverted().transform((x0_px, 0))[0]
    for t, txt, y in group:
        was_px = t.get_window_extent(rend).x0
        t.set_ha("left")
        t.set_position((x0_ns, y))
        print(f"  group label {txt!r}: left edge moved "
              f"{(x0_px - was_px) / fig.dpi:+.3f} in -> both start at "
              f"{x0_ns:.1f} ns")


    return sep_y


def _draw_group_rule(fig, ax, bars, ys, i):
    """The dashed Path-2 / Path-4 divider and the two group names beside it. [C82]"""
    sep_y = (ys[i - 1] + ys[i]) / 2.0
    ax.axhline(sep_y, color=INK, linestyle=(0, (5, 3.5)),
               linewidth=1.1, zorder=1)
    return _group_names(fig, ax, bars, ys, i, sep_y)



# A duration strip is drawn through the bar's own model -> drawn map. [C83]
def drawn_at(b, t_ns, wide):
    """model ns from the bar's start -> drawn x (axis ns)."""
    m = d = 0.0
    for _k, ns in b["segs"]:
        w = wide[ns]
        if ns > 0 and t_ns <= m + ns:
            return d + (t_ns - m) * (w / ns)
        m += ns
        d += w
    return d + (t_ns - m)


def _model_at(b, seq):
    """model ns from the bar's start to the END of 1-based segment `seq`."""
    return sum(ns for _, ns in b["segs"][:seq])


def draw(bars, out_path, annotated, combined=False):
    foot_h = 1.50 if annotated else 0.0
    title_h = 0.34 if annotated else 0.0
    # The frozen canvas; the combined preview grows one row per bar. [C84]
    path = None if combined else int(bars[0]["path"])
    assert combined or all(int(b["path"]) == path for b in bars), (
        "a per-path render must hold one path's bars")
    if combined:
        fig_h = (PLOT_H + foot_h + title_h
                 + (max(0, len(bars) - 4)
                    + (HEADROOM - HEADROOM_BASE)) * ROW_IN)
    else:
        fig_h = PAPER_H_IN[STYLE][path] + foot_h + title_h
    RES_HEAD = _res_head()
    fig, ax = plt.subplots(figsize=(FIG_W, fig_h))
    used = set()
    seg_labels = []          # (text artist, drawn segment ns, row y, bucket spec)
    tick_x = {}              # row y -> the measured tick's x, for the dodge below
    end_lab = []             # (text artist, row y) -- the bar-end labels

    ys = list(range(len(bars) - 1, -1, -1))          # first bar on top

    # y axis: two-line tick labels, horizontal, centred per line. [C85]
    wrap = {"IntraC": "IntraC", "InterC": "InterC",
            "InterD": "InterD", "InterC/D": "InterCD"}
    ax.set_yticks(ys)
    # Second y label line = the opcode. [C86]
    ax.set_yticklabels([f"{wrap[b['name']]}\n"
                        + (OPCODE_DISPLAY.get(b['opcode'], b['opcode'])
                           if b['opcode'] not in ('R', 'W') else b['kind'])
                        for b in bars],
                       fontsize=TS_Y_TICK, color=INK, linespacing=Y_LABEL_LS,
                       ha="right", va="center", multialignment="center")
    # x limits (history in log.md). [C87]
    ax.set_xlim(0, X_MAX)
    # x tick step 200. [C88]
    ax.set_xticks(range(0, X_TICK_MAX + 1, X_TICK_STEP))
    # y floor = the strip stack plus a margin; HEADROOM on top for the legend. [C89]
    ax.set_ylim(-BAR_H / 2 - N_STRIP * (STRIP_GAP + STRIP_H) - 0.20,
                len(bars) - 1 + BAR_H / 2 + RES_HEAD + HEADROOM)
    # Axis title: not 'median latency' (device samples are batch means). [C90]
    ax.set_xlabel("Latency (ns)", fontsize=TS_AXIS, color=INK,
                  labelpad=3)
    # shared frame + grid: black box, gray dashed grid on both axes. The
    # horizontal lines land on the y ticks, i.e. on each bar's centre line.
    frame_axes(ax)
    # Design-canvas frame weights. [C91]
    for sp in ax.spines.values():
        sp.set_linewidth(1.8)
    ax.tick_params(which="both", width=1.4)
    ax.tick_params(axis="x", labelsize=TS_X_TICK)
    # pad=6 (not the 3.5 default): the two-line blocks sit 6 pt off the spine.
    ax.tick_params(axis="y", length=0, pad=6)   # bar names are the y "ticks"

    # Margins: top breathing room, right measured with ink_overflow. [C92]
    fig.subplots_adjust(left=0.115, right=0.9755,
                        top=1.0 - (title_h + 0.20) / fig_h,
                        bottom=(foot_h + 0.55) / fig_h)

    # Left margin: measured from the widest y tick label. [C93]
    LEFT_PAD_IN = 0.025
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x0_px = min(t.get_window_extent(rend).x0 for t in ax.get_yticklabels())
    fig_w_px = fig.get_figwidth() * fig.dpi
    shift = (x0_px - LEFT_PAD_IN * fig.dpi) / fig_w_px
    fig.subplots_adjust(left=0.115 - shift)

    # Bottom margin: measured, two passes. [C94]
    BOT_PAD_IN = 0.03
    for _ in range(2):
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        lowest = min([t.get_window_extent(rend).y0 for t in ax.get_yticklabels()]
                     + [t.get_window_extent(rend).y0 for t in ax.get_xticklabels()]
                     + [ax.xaxis.label.get_window_extent(rend).y0])
        short_px = (foot_h + BOT_PAD_IN) * fig.dpi - lowest
        if abs(short_px) < 1.0:
            break
        fig.subplots_adjust(bottom=fig.subplotpars.bottom
                            + short_px / (fig.get_figheight() * fig.dpi))

    # top: same back-solve.  With horizontal labels nothing rises above its
    # row, so this is a no-op unless a future edit makes the labels taller.
    TOP_PAD_IN = 0.03
    for _ in range(2):
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        highest = max(t.get_window_extent(rend).y1 for t in ax.get_yticklabels()
                      if t.get_text())
        over_px = highest - (fig.get_figheight() - title_h - TOP_PAD_IN) * fig.dpi
        if over_px <= 1.0:
            break
        fig.subplots_adjust(top=fig.subplotpars.top
                            - over_px / (fig.get_figheight() * fig.dpi))

    # Label-fit widening on the settled axes. [C95]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    wide = {}
    # Branch-strip legs are measured too. [C96]
    for ns in sorted({ns for b in bars
                      for _, ns in list(b["segs"]) + list(b.get("hidden", []))
                      + [("", ns) for _, _, ns in b.get("beside", [])
                         + b.get("beside_hidden", [])]}):
        probe = ax.text(0, 0, f"{ns:.0f}", ha="center", va="center_baseline",
                        fontsize=TS_SEG, color=INK)
        fig.canvas.draw()
        w_ns = probe.get_window_extent(rend).width / px_per_ns
        probe.remove()
        # int(), not the float max() would return when ns wins: drawn_ns is a
        # rendered width in whole ns and the CSV column has always been one.
        wide[ns] = int(max(ns, math.ceil(w_ns + 2 * SEG_PAD_NS)))
        print(f"  '{ns:.0f}' label {w_ns:5.1f} ns wide -> segment drawn at "
              f"{wide[ns]:3d} ns ({(wide[ns] - w_ns) / 2:.1f} ns of slack "
              f"per side)")

    # One width for every label-bound segment. [C97]
    floor_ns = [ns for ns in wide if wide[ns] > ns]
    for digits in sorted({len(f"{ns:.0f}") for ns in floor_ns}):
        group = [ns for ns in floor_ns if len(f"{ns:.0f}") == digits]
        common = max(wide[ns] for ns in group)
        for ns in group:
            wide[ns] = common
        print(f"  {digits}-digit label-bound segments share {common} ns")

    for b, y in zip(bars, ys):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            # One undivided block at the measured length. [C98]
            span = b["meas"]
            ax.barh(y, span, height=BAR_H, color=UNEXPLAINED_FILL,
                    edgecolor="white", linewidth=1.2, zorder=2)
            b["_undiv_text"] = ax.text(
                span / 2.0, y, "unmodeled" if b.get("host_ntw") else UNEXPLAINED_TEXT, ha="center",
                va="center_baseline", fontsize=TS_SEG, color=INK, zorder=4)
            b["drawn"] = span
            b["end_x"] = span    # its length IS the measurement; no residual
            b["spans"] = []      # undivided: no CHA visit to hang a strip on
            b["seg_x"] = []      # ... and no fork for a branch strip either
            continue
        left = 0.0
        spans = []               # DRAWN (left, width) of each CHA visit
        seg_x = [0.0]            # DRAWN x after each segment; seg_x[k] is the
                                 # left edge of segment k, i.e. where a branch
                                 # with fork_after = k hangs from
        for key, ns in b["segs"]:
            spec = BUCKET[key]
            # every segment draws at max(its model value, its label-fit
            # minimum) — see SEG_PAD_NS
            ns_draw = wide[ns]
            # Hatch ink: a separate unfilled rectangle for the white separator. [C99]
            hink = HATCH_INK.get(key)
            ax.barh(y, ns_draw, height=BAR_H, left=left, color=spec[1],
                    hatch=spec[2], edgecolor=hink or "white",
                    linewidth=1.2 if hink is None else 0.0, zorder=2)
            if hink is not None:
                ax.barh(y, ns_draw, height=BAR_H, left=left, color="none",
                        edgecolor="white", linewidth=1.2, zorder=3)
            used.add(key)
            if ns >= 10:                              # direct value label —
                # The digit is centred in the drawn segment (va center_baseline). [C100]
                t = ax.text(left + ns_draw / 2, y, f"{ns:.0f}", ha="center",
                            va="center_baseline", fontsize=TS_SEG,
                            color=spec[3], zorder=4)
                seg_labels.append((t, ns_draw, y, spec))
            if key == "tor":
                # The span a parallel strip has to match, in drawn ns. [C101]
                spans.append((left, ns_draw))
            left += ns_draw
            seg_x.append(left)
        b["drawn"] = left
        b["spans"] = spans
        b["seg_x"] = seg_x
        # The residual, on every split bar. [C102]
        delta = b["meas"] - b["model"]               # + -> model too short
        x_meas = left + delta
        lo, hi = (left, x_meas) if delta >= 0 else (x_meas, left)
        # Neither residual mark is on the paper cut. [C103]
        if STYLE == "paper":
            b["drawn"] = b["end_x"] = candidate_gap(
                ax, b, y, left, delta, BAR_H, TS_SEG, RESID_INK)
        elif hi > lo:
            # Fill the residual block only when it sits past the bar. [C104]
            ax.barh(y, hi - lo, height=BAR_H, left=lo,
                    color="white" if delta >= 0 else "none",
                    edgecolor=RESID_INK, linewidth=RESID_LW,
                    hatch=RESID_HATCH["under" if delta >= 0 else "over"],
                    zorder=3)
        if STYLE != "paper":
            tick_x[y] = x_meas
            ax.plot([x_meas, x_meas], [y - BAR_H / 2, y + BAR_H / 2],
                    color=INK, linewidth=1.8, solid_capstyle="butt", zorder=6)
            b["drawn"] = max(left, x_meas)
            b["end_x"] = b["drawn"]

    # The end label: '<measured> (<measured - model>) [<TOR residency>]'. [C105]
    fig.canvas.draw()
    _rend = fig.canvas.get_renderer()
    _inv = ax.transData.inverted()
    _x0 = ax.transData.transform((0, 0))[0]
    for b in bars:
        t_und = b.get("_undiv_text")
        if t_und is None:
            continue
        bb = t_und.get_window_extent(_rend)
        w_ns = _inv.transform((bb.x1, 0))[0] - _inv.transform((bb.x0, 0))[0]
        if w_ns > b["end_x"]:
            # WORD_PAD_NS: 3 x END_PAD_NS around a moved word. [C106]
            WORD_PAD_NS = 3 * END_PAD_NS
            t_und.set_ha("left")
            t_und.set_position((b["end_x"] + WORD_PAD_NS,
                                t_und.get_position()[1]))
            b["end_x"] = b["end_x"] + WORD_PAD_NS + w_ns + 2 * END_PAD_NS
        else:
            b["end_x"] = max(b["end_x"], _inv.transform((bb.x1, 0))[0])

    # No end label on the paper cut. [C107]
    if STYLE != "paper":
        for b, y in zip(bars, ys):
            resid = ("--" if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model"))
                     else f"{b['meas'] - b['model']:+.0f}")
            if b.get("nt_res_ns") is not None:
                # NT bars: S1's entry / the other socket's entry. [C108]
                nn = b.get("nested_res_ns")
                tor = (f" [{b['nt_res_ns']:.0f}]" if nn is None else
                       f" [{b['nt_res_ns']:.0f}/{nn:.1f}]" if nn < 10 else
                       f" [{b['nt_res_ns']:.0f}/{nn:.0f}]")
            else:
                tor = b.get("tor_label", tor_res_text(label(b)))
            t = ax.text(b["end_x"] + END_PAD_NS, y,
                        f"{b['meas']:.0f} ({resid})\n{tor.strip()}",
                        ha="left", va="center_baseline", fontsize=TS_END,
                        color=INK, zorder=6)
            end_lab.append((t, y))

    # History of the read-bar residual mark. [C109]

    # The parallel strip: one lookup strip under every TOR insertion visit. [C110]
    def _free_level(placed, x0, x1, lo=0):
        lvl = lo
        while any(l == lvl and x0 < b1 - 1e-9 and b0 < x1 - 1e-9
                  for l, b0, b1 in placed):
            lvl += 1
        return lvl

    def _draw_strip(y, lvl, x, w, k):
        # level lvl's TOP sits (lvl + 1) x (GAP + H) under the bar's lower edge
        ys_ = y - BAR_H / 2 - (lvl + 1) * (STRIP_GAP + STRIP_H)
        # Hatch ink for strips, as for the in-bar segments. [C111]
        hink = HATCH_INK.get(k)
        ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                color=BUCKET[k][1], hatch=BUCKET[k][2],
                edgecolor=hink or "white",
                linewidth=0.8 if hink is None else 0.0, zorder=2)
        if hink is not None:
            ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                    color="none", edgecolor="white", linewidth=0.8, zorder=3)
        used.add(k)                        # or the legend would not list it

    max_lvl = 0
    for b, y in zip(bars, ys):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            continue                       # undivided: no visit to hang on
        # One strip per CHA visit, paired with its drawn span. [C112]
        assert len(b["par"]) == len(b["spans"]), \
            f"{b['name']}: {len(b['par'])} strips for {len(b['spans'])} visits"
        placed, strips = [], []            # (lvl, x0, x1) / (k, x, w, lvl)

        def _put(k, x, w, lvl):
            strips.append((k, x, w, lvl))
            placed.append((lvl, x, x + w))

        for (k, _ns), (x, w) in zip(b["par"], b["spans"]):
            _put(k, x, w / 2.0, 0)
        # THE SUB-STRIP over the second half of a segment (`under`): a `Data
        # Fwd` span under a `Comp` that both completes and forwards.  Level 0.
        for fork, k, ns in b.get("under", []):
            x0, x1 = b["seg_x"][fork - 1], b["seg_x"][fork]
            _put(k, x0 + (x1 - x0) / 2.0, (x1 - x0) / 2.0, 0)
        # The branch strips (`hidden`): one per fork, legs head to tail. [C113]
        leg_pos = []
        # Branch legs follow the bar's model -> drawn map (2026-09-06). [C114]
        for fork, legs in b.get("hidden_groups", []):
            t = _model_at(b, fork)
            x = b["seg_x"][fork]
            ends = []
            for _k, ns in legs:
                t += ns
                ends.append(drawn_at(b, t, wide))
            lvl = _free_level(placed, x, ends[-1])
            for (k, ns), xe in zip(legs, ends):
                _put(k, x, xe - x, lvl)
                leg_pos.append((x, xe - x, lvl))
                b.setdefault("_par_drawn", {})[("hidden", len(leg_pos) - 1)] = xe - x
                x = xe
        # A leg beside a critical segment (`beside`). [C115]
        for i, (seq, k, ns) in enumerate(b.get("beside", [])):
            t0 = _model_at(b, seq - 1)
            x = b["seg_x"][seq - 1]
            xe = drawn_at(b, t0 + ns, wide)
            _put(k, x, xe - x, _free_level(placed, x, xe))
            b.setdefault("_par_drawn", {})[("beside", i)] = xe - x
        # A leg beside a hidden leg (`beside_hidden`). [C116]
        for i, (idx, k, ns) in enumerate(b.get("beside_hidden", [])):
            px, _pw, plvl = leg_pos[idx - 1]
            # its parent leg's own model start, so the same map applies
            pt = _model_at(b, b["hidden_groups"][0][0]) + sum(
                n for _, n in b["hidden"][:idx - 1])
            xe = drawn_at(b, pt + ns, wide)
            _put(k, px, xe - px, _free_level(placed, px, xe, lo=plvl + 1))
            b.setdefault("_par_drawn", {})[("beside_hidden", i)] = xe - px
        for k, x, w, lvl in strips:
            _draw_strip(y, lvl, x, w, k)
            max_lvl = max(max_lvl, lvl)
        b["strip_levels"] = (max(l for *_, l in strips) + 1) if strips else 0
    assert max_lvl < N_STRIP, (
        f"a bar packs {max_lvl + 1} strip levels but N_STRIP is {N_STRIP} -- "
        f"raise N_STRIP (and re-cut BAR_H for the residency band)")
    # The band-limiting depth: only the stacks of the rows above count. [C117]
    N_BAND = max([b.get("strip_levels", 0) for b, below in zip(bars, bars[1:])
                  if label(below) in TOR_RES and TOR_RES[label(below)][0][0] is not None]
                 or [0]) or 1
    print(f"  strip stack: {max_lvl + 1} level(s) used of N_STRIP {N_STRIP}; "
          f"{N_BAND} of them limit a residency band"
          + ("   per bar: " + "  ".join(f"{label(b)}={b.get('strip_levels', 0)}"
                                        for b in bars)
             if os.environ.get("LEG_DEBUG") else ""))

    # The TOR residency span: after the strips, before the legend. [C118]
    def _res_drawn_at(b, t_ns):
        """model time (ns from the bar's start) -> DRAWN x (axis ns). [C119]"""
        m = d = 0.0
        for _k, ns in b["segs"]:
            w = wide[ns]
            if ns > 0 and t_ns <= m + ns:
                return d + (t_ns - m) * (w / ns)
            m += ns
            d += w
        return d + (t_ns - m)

    def _res_anchor(b):
        """(model time, drawn x) at the MIDDLE of the FIRST TOR Insertion."""
        m = d = 0.0
        for k, ns in b["segs"]:
            if k == "tor":
                return m + ns / 2.0, d + wide[ns] / 2.0
            m += ns
            d += wide[ns]
        return None

    def _res_anchor2(b, nth=1):
        """(model time, drawn x) where the OTHER socket's entry opens. [C120]"""
        m = d = 0.0
        seen = 0
        for k, ns in b["segs"]:
            m += ns
            d += wide[ns]
            if k == "upi":
                seen += 1
                if seen == nth:
                    return m, d
        return None

    def _nested_res_ns(b, key):
        """The OTHER socket's nested entry in ns, or None when the row has
        no second entry to draw. [C121]
        """
        if b.get("nested_res_ns") is not None:
            return b["nested_res_ns"]
        v = TOR_RES.get(key, ((),))[0]
        return v[1] if len(v) > 1 else None

    def _imark(x0, x1, yl, cap=RES_CAP, dashed=False, lw=None):
        """One I-shaped span: the line and its two end caps.  The caps are
        always solid; a dashed line marks the OTHER socket's entry."""
        kw = dict(color=RES_INK, linewidth=RES_LW if lw is None else lw,
                  zorder=5)
        if dashed:
            ax.plot([x0, x1], [yl, yl], linestyle=(0, RES_DASH),
                    dash_capstyle="butt", **kw)
        else:
            ax.plot([x0, x1], [yl, yl], solid_capstyle="butt", **kw)
        for xc in (x0, x1):
            ax.plot([xc, xc], [yl - cap, yl + cap], solid_capstyle="butt", **kw)

    res_top = {}          # row y -> the highest ink this row now carries
    res_end = {}          # row y -> the span's right edge, in axis ns
    res_xy = {}           # row y -> (left, right) of the span, in axis ns
    two_level = []        # rows that stack two marks (every row that measures
                          # a nested entry: all of Path 4, plus IntraC NT W)
    for b, y in zip(bars, ys):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            continue                      # no TOR Insertion to anchor on
        key = label(b)
        if key in TOR_RES and TOR_RES[key][0][0] is not None:
            r_req = TOR_RES[key][0][0]
        elif b.get("nt_res_ns") is not None:
            r_req = b["nt_res_ns"]        # the NT bars: frozen with the bar
        else:
            continue                      # unmeasured, or the gates withheld it
        a = _res_anchor(b)
        if a is None:
            continue
        t0, x0 = a
        x1 = _res_drawn_at(b, t0 + r_req)
        nested_ns = _nested_res_ns(b, key)
        stacked = nested_ns is not None
        if not stacked:
            yl = y + BAR_H / 2 + RES_OFF
            _imark(x0, x1, yl)
            res_top[y] = yl + RES_CAP
        else:
            # level 2, the requester's entry, solid, over the secondary
            yl = y + BAR_H / 2 + RES_OFF2
            _imark(x0, x1, yl, cap=RES_CAP2, lw=RES_LW2)
            res_top[y] = yl + RES_CAP2
        res_end[y] = x1
        res_xy[y] = (x0, x1)
        b["res_span"] = (x0, x1)
        # The nested-TOR mark: requester's entry solid, other socket's dashed, above the bar. [C122]
        if stacked:
            # Two far-home entries, two marks (the Path-4 NT W). [C123]
            if b.get("nested_rrq_ns") is not None and b.get("nested_wbq_ns") is not None:
                marks = [(1, b["nested_rrq_ns"]), (3, b["nested_wbq_ns"])]
            else:
                marks = [(1, nested_ns)]
            y1 = y + BAR_H / 2 + RES_OFF1
            xs = []
            for nth, ns_ in marks:
                a2 = _res_anchor2(b, nth)
                assert a2 is not None, (
                    f"{key}: a nested entry of {ns_:.1f} ns was measured but "
                    f"the chain has no UPI Cross #{nth} to open it after")
                t2, x2 = a2
                x3 = _res_drawn_at(b, t2 + ns_)
                _imark(x2, x3, y1, cap=RES_CAP2, dashed=True, lw=RES_LW2)
                xs += [x2, x3]
            b["nested_span"] = (min(xs), max(xs))
            # The row's span is the union of its marks. [C124]
            res_end[y] = max(x1, max(xs))
            res_xy[y] = (min(x0, min(xs)), max(x1, max(xs)))
            two_level.append(y)

    # The group rule between the last Path-2 bar and the first Path-4 bar. [C125]
    boundary = [i for i in range(1, len(bars))
                if bars[i]["path"] != bars[i - 1]["path"]]
    assert len(boundary) <= 1, (
        f"expected at most one Path-2/Path-4 boundary, got {boundary}"
        " -- the dashed rule has nowhere to go")
    # A per-path render has no boundary. [C126]
    if boundary:
        _draw_group_rule(fig, ax, bars, ys, boundary[0])
    # Geometry report: bar and strip thickness are results; print them. [C127]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    y_lo, y_hi = ax.get_ylim()
    row_in = ax.get_window_extent(rend).height / (y_hi - y_lo) / fig.dpi
    floor = -BAR_H / 2 - N_STRIP * (STRIP_GAP + STRIP_H)
    print(f"  geometry: row {row_in:.3f} in, bar {BAR_H * row_in:.3f} in, "
          f"strip {STRIP_H * row_in:.3f} in, gap {STRIP_GAP * row_in:.3f} in, "
          f"strips end {floor:+.3f} rows -> "
          f"{(floor - y_lo) * row_in:+.3f} in above the axis floor")
    # The residency band, reported. [C128]
    band = (1 - BAR_H / 2 - N_BAND * (STRIP_GAP + STRIP_H)) - BAR_H / 2
    below = RES_OFF - RES_CAP
    above = band - (RES_OFF + RES_CAP)
    # The lower nested mark sits in the strip band. [C129]
    if two_level:
        # The two-level rows: three daylights, all reported. [C130]
        top2 = RES_OFF2 + RES_CAP2
        gap12 = (RES_OFF2 - RES_CAP2) - (RES_OFF1 + RES_CAP2)
        print(f"  two-level rows (y={', '.join(f'{v:.0f}' for v in two_level)}): "
              f"secondary cap {(RES_OFF1 - RES_CAP2) * row_in:+.3f} in off the bar, "
              f"{gap12 * row_in:+.3f} in between the caps, requester's cap "
              f"{(band - top2) * row_in:+.3f} in under the row above's strips")
        # The three daylights are the constants themselves. [C131]
        assert RES_OFF1 - RES_CAP2 >= RES_GAP2 - 1e-9 \
            and gap12 >= RES_GAP2 - 1e-9 \
            and band - top2 >= 0.012, \
            "the two-level residency stack does not fit the band"
    print(f"  residency band {band:.3f} rows ({band * row_in:.3f} in): line at "
          f"+{RES_OFF:.3f} rows, cap {2 * RES_CAP:.3f} rows -> "
          f"{below * row_in:+.3f} in of daylight to the bar below it and "
          f"{above * row_in:+.3f} in to the strips above")
    assert below > 0 and above > 0, (
        f"the TOR residency line does not fit the {band:.3f}-row band between "
        f"a bar's top edge and the row above's strips -- thin RES_CAP, lower "
        f"RES_OFF, or thin BAR_H")
    if res_end:
        # THE PAPER CUT DRAWS NO MEASURED TICK, so there is nothing to compare
        # the span's right edge against; the report then prints the span alone.
        def _vs_tick(b, yy):
            if yy not in tick_x:
                return "no tick on this cut"
            return (f"measured tick {tick_x[yy]:6.1f}, "
                    + ("entry outlives the request"
                       if b["res_span"][1] > tick_x[yy] else "entry closes first"))
        print(f"  residency spans: rightmost right edge "
              f"{max(res_end.values()):.0f} axis ns of {X_MAX}"
              + "".join(f"\n    {label(b):<21} "
                        f"{b['res_span'][0]:6.1f} ->{b['res_span'][1]:7.1f} "
                        f"drawn ns   ({_vs_tick(b, yy)})"
                        + (f"\n    {'':<21} "
                           f"{b['nested_span'][0]:6.1f} ->{b['nested_span'][1]:7.1f} "
                           f"drawn ns   (nested, dashed, level 1)"
                           if "nested_span" in b else "")
                        for b, yy in zip(bars, ys) if "res_span" in b))

    # The hypothesis star on GDir Lkup (2026-09-04). [C132]
    gdir_vals = {ns for b in bars if not (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model"))
                 for k, ns in b["segs"] if k == "gdir"}
    starred = len(gdir_vals) > 1
    if starred:
        print(f"  hypothesis star ON: gdir drawn at {sorted(int(v) for v in gdir_vals)} ns "
              f"-- the larger value is the D2C relay premium (freeze_i_bars.D2C_RELAY)")

    def leg_label(k):
        # `*` on GDir Lkup: the device bars' value is assumed. [C133]
        star = "*" if (k == "gdir" and (starred or annotated)) else ""
        return BUCKET[k][0] + star

    # The legend lists what this render drew. [C134]
    keys = [k for k in LEGEND_ORDER if k in used]
    # One swatch per label. [C135]
    _seen, _keys = set(), []
    for k in keys:
        if BUCKET[k][0] in _seen:
            continue
        _seen.add(BUCKET[k][0])
        _keys.append(k)
    keys = _keys
    _missing = {BUCKET[k][0] for k in used} - {BUCKET[k][0] for k in keys}
    assert not _missing, f"drawn buckets missing from the legend: {sorted(_missing)}"

    handles = [Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                     edgecolor=HATCH_INK.get(k, "white"), label=leg_label(k))
               for k in keys]
    # Upper right, flush into the corner, tight packing. [C136]
    _HS = lambda kk: [Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                                        edgecolor=HATCH_INK.get(k, "white"),
                                        label=leg_label(k)) for k in kk]
    # The legend picks its own size and shape. [C137]
    LEG_NCOL = (2, 3, 4, 5, 6)
    # LEG_MIN_GAP_IN 0.10 -> 0.03 in. [C138]
    LEG_MIN_GAP_IN = 0.03
    # The split shape is a grid of corner block sizes. [C139]
    LEG_SPLIT_TOP = [(nc, nc * rows) for nc in (2, 3) for rows in (2, 3, 4, 5)]
    # Legend packing tightened (2026-09-06). [C140]
    _LEGKW = dict(loc="upper right", handlelength=0.40, handleheight=0.80,
                  labelspacing=0.05, columnspacing=0.16, handletextpad=0.12,
                  borderpad=0.04, **dict(LEGEND_KW, borderaxespad=0.0))

    def _min_gap(arts):
        """Smallest daylight between ANY block and ANY row, design-canvas
        inches; a row is clear when it clears every block."""
        fig.canvas.draw()
        r = fig.canvas.get_renderer()
        boxes = [a.get_frame().get_window_extent(r) for a in arts]
        # A block that leaves the plot box is not a candidate. [C141]
        axb = ax.get_window_extent(r)
        out = max(max(axb.x0 - b.x0, b.x1 - axb.x1,
                      axb.y0 - b.y0, b.y1 - axb.y1) for b in boxes)
        if out > 0.5:
            return -out / fig.dpi
        # A row ends at its end label. [C142]
        lab_x1 = {y: t.get_window_extent(r).x1 for t, y in end_lab}
        worst = None
        for b, y in zip(bars, ys):
            yb = ax.transData.transform((0, y))[1]
            half = abs(ax.transData.transform(
                (0, res_top.get(y, y + BAR_H / 2)))[1] - yb)
            end_px = max(ax.transData.transform((b["drawn"], y))[0],
                         ax.transData.transform((res_end.get(y, 0.0), y))[0],
                         lab_x1.get(y, 0.0))
            g = min(max((bx.x0 - end_px) / fig.dpi,
                        (bx.y0 - (yb + half)) / fig.dpi) for bx in boxes)
            worst = g if worst is None else min(worst, g)
        return worst if worst is not None else 0.0

    def _one(fs, nc):
        return [ax.legend(handles=handles, ncol=nc, **dict(_LEGKW, fontsize=fs))]

    def _split(fs, ncol_top, n_top):
        """Corner block, then a one-column block under it, right-aligned."""
        if not 0 < n_top < len(keys):
            return None
        top, rest = keys[:n_top], keys[n_top:]
        A = ax.legend(handles=_HS(top), ncol=ncol_top,
                      **dict(_LEGKW, fontsize=fs))
        ax.add_artist(A)
        fig.canvas.draw()
        r = fig.canvas.get_renderer()
        ab = A.get_frame().get_window_extent(r)
        axb = ax.get_window_extent(r)
        # B's upper-RIGHT corner sits on A's lower-right one, overlapped by a
        # border width so the two white faces tile without a seam.
        B = ax.legend(handles=_HS(rest), ncol=1,
                      **dict(_LEGKW, fontsize=fs,
                             bbox_to_anchor=((ab.x1 - axb.x0) / axb.width,
                                             (ab.y0 - axb.y0
                                              + 1.2 * fig.dpi / 72.0)
                                             / axb.height),
                             bbox_transform=ax.transAxes))
        return [A, B]

    def _try(build):
        arts = build()
        if arts is None:
            return None
        g = _min_gap(arts)
        for a in arts:
            a.remove()
        return g

    def _pick_legend():
        """The legend SHAPE is searched at the one size (PLOT_STYLE.md s2). [C143]"""
        fs = TS_LEGEND
        one = max(((_try(lambda: _one(fs, nc)), nc) for nc in LEG_NCOL),
                  key=lambda t: t[0])
        if one[0] >= LEG_MIN_GAP_IN:
            return fs, ("one", one[1]), one[0]
        if os.environ.get("LEG_DEBUG"):
            print(f"    [{fs:.0f} pt] one: " +
                  " ".join(f"n{nc}={_try(lambda: _one(fs, nc)):+.3f}"
                           for nc in LEG_NCOL) +
                  "  split: " +
                  " ".join(f"{nc}x{n}={(_try(lambda: _split(fs, nc, n)) or float('nan')):+.3f}"
                           for nc, n in LEG_SPLIT_TOP))
        best = None
        for nc, n_top in LEG_SPLIT_TOP:
            g = _try(lambda: _split(fs, nc, n_top))
            if g is not None and (best is None or g > best[0]):
                best = (g, nc, n_top)
        if best is not None and best[0] >= LEG_MIN_GAP_IN:
            return fs, ("split", best[1], best[2]), best[0]
        # Nothing clears: the type does not move; the fit report prints the overlap. [C144]
        return fs, ("one", one[1]), one[0]

    _fs, _shape, _gap = _pick_legend()
    print(f"  legend: {_fs:.0f} pt (fixed, FS_D_LEGEND), "
          f"{f'{_shape[1]}-col corner of {_shape[2]} + 1 column under it' if _shape[0] == 'split' else f'one block, ncol {_shape[1]}'}"
          f", {_gap:+.3f} in of design-canvas daylight from the nearest row")
    if _shape[0] == "split":
        _arts = _split(_fs, _shape[1], _shape[2])
        # One L-shaped outline around both blocks. [C145]
        fig.canvas.draw()
        _r = fig.canvas.get_renderer()
        _A, _B = (a.get_frame().get_window_extent(_r) for a in _arts)
        for a in _arts:
            a.get_frame().set_edgecolor("none")
            a.set_zorder(10)
        _inv = fig.transFigure.inverted()
        _pts = _inv.transform([(_A.x0, _A.y1), (_A.x1, _A.y1), (_A.x1, _B.y0),
                               (_B.x0, _B.y0), (_B.x0, _A.y0), (_A.x0, _A.y0)])
        fig.add_artist(matplotlib.patches.Polygon(
            _pts, closed=True, transform=fig.transFigure, fill=False,
            edgecolor=INK, linewidth=1.2, zorder=12))
        leg, leg_arts = _arts[0], _arts
    else:
        leg = ax.legend(handles=handles, ncol=_shape[1],
                        **dict(_LEGKW, fontsize=_fs))
        leg.get_frame().set_linewidth(1.2)
        leg.set_zorder(10)
        leg_arts = [leg]

    # A label wider than its segment is lifted above the bar. [C146]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    # The measured-tick dodge. [C147]
    TICK_PAD_NS = 6.0        # daylight a digit keeps from the tick, in drawn ns
    # WHICH NUMBERS THE PAPER CUT DROPS, named, on every render: a deleted
    # label is invisible in the PDF, so the run has to say what went.
    dropped_labels = []
    label_of_row = {yy: label(bb) for bb, yy in zip(bars, ys)}
    for t, ns_draw, y, spec in seg_labels:
        w_ns = t.get_window_extent(rend).width / px_per_ns
        cx0 = t.get_position()[0]
        xm = tick_x.get(y)
        hits_tick = (xm is not None
                     and cx0 - w_ns / 2 - TICK_PAD_NS < xm
                     < cx0 + w_ns / 2 + TICK_PAD_NS)
        if hits_tick:
            seg_lo, seg_hi = cx0 - ns_draw / 2, cx0 + ns_draw / 2
            left_room = (xm - TICK_PAD_NS) - seg_lo
            right_room = seg_hi - (xm + TICK_PAD_NS)
            if max(left_room, right_room) >= w_ns:
                t.set_position(((seg_lo + w_ns / 2) if left_room >= right_room
                                else (seg_hi - w_ns / 2), t.get_position()[1]))
                continue
        elif w_ns <= ns_draw:
            continue
        # A leg whose number is already on its bar drops its label. [C148]
        if sum(1 for tt, _, yy, _ in seg_labels
               if yy == y and tt.get_text() == t.get_text()) > 1:
            t.set_text("")
            continue
        # The paper cut deletes such a label instead of lifting it. [C149]
        if STYLE == "paper":
            dropped_labels.append((label_of_row[y], t.get_text()))
            t.set_text("")
            continue
        cx = min(max(t.get_position()[0], x_lo + w_ns / 2), x_hi - w_ns / 2)
        # va baseline; a lifted label clears the residency line. [C150]
        span = res_xy.get(y)
        over = (span is not None
                and cx - w_ns / 2 < span[1] and span[0] < cx + w_ns / 2)
        t.set_position((cx, y + BAR_H / 2
                        + ((res_top[y] - (y + BAR_H / 2)) + 0.03 if over else 0.03)))
        t.set_va("baseline")
        t.set_color(spec[1])          # the fill color: white would vanish here

    if dropped_labels:
        print("  paper cut, value labels DELETED (too wide for their own "
              "segment; the legend still names the bucket):")
        for nm, txt in dropped_labels:
            print(f"    {nm:<21} {txt}")

    # Fit report for the legend against the bars. [C151]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    lbs = [a.get_frame().get_window_extent(rend) for a in leg_arts]
    # The row ends at the end label. [C152]
    x_lo_, x_hi_ = ax.get_xlim()
    px_per_ns_ = ax.get_window_extent(rend).width / (x_hi_ - x_lo_)
    ax_x0 = ax.get_window_extent(rend).x0
    lab_r = {y: t.get_window_extent(rend).x1 for t, y in end_lab}
    rightmost = (max((px - ax_x0) / px_per_ns_ + x_lo_ for px in lab_r.values())
                 if lab_r else None)
    print(f"  longest bar: {max(b['drawn'] for b in bars):.0f} axis ns "
          f"of {x_hi_:.0f}; rightmost end-label ink "
          + ("none (paper cut)" if rightmost is None
             else f"{rightmost:.0f} axis ns"))
    ok = True
    for b, y in zip(bars, ys):
        yb = ax.transData.transform((0, y))[1]
        # THE ROW'S TOP IS THE RESIDENCY CAP where one is drawn, not the bar's
        # top edge: the line is the highest ink the row carries.
        half = abs(ax.transData.transform((0, res_top.get(y, y + BAR_H / 2)))[1]
                   - yb)
        end_px = max(lab_r.get(y, ax.transData.transform((b["drawn"], y))[0]),
                     ax.transData.transform((res_end.get(y, 0.0), y))[0])
        # A row is clear when it clears every legend block. [C153]
        per = [(max((lb.x0 - end_px) / fig.dpi, (lb.y0 - (yb + half)) / fig.dpi),
                "horizontal" if (lb.x0 - end_px) >= (lb.y0 - (yb + half))
                else "vertical") for lb in lbs]
        gap_in, axis = min(per, key=lambda t: t[0])
        ok = ok and gap_in > 0
        print(f"  legend vs {label(b):<21} {gap_in:+.3f} in {axis} daylight on "
              f"the design canvas ({gap_in / 2:+.3f} in printed) -> "
              f"{'FITS' if gap_in > 0 else 'OVERLAPS'}")
    if not ok:
        print("  ^^ legend OVERLAPS a bar -- fix it with ncol / the packing / "
              "the x limit / BAR_H, never by shrinking the type "
              "(PLOT_STYLE.md s2) and never by moving the canvas (s1b)")

    # Fit report for the two-line y tick labels. [C154]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    y_lo, y_hi = ax.get_ylim()
    row_in = ax.get_window_extent(rend).height / (y_hi - y_lo) / fig.dpi
    g1 = ax.text(0, 0, "Intra", fontsize=TS_Y_TICK, linespacing=Y_LABEL_LS)
    g2 = ax.text(0, 0, "Intra\nC", fontsize=TS_Y_TICK,
                 linespacing=Y_LABEL_LS)
    fig.canvas.draw()
    gap_in = (g2.get_window_extent(rend).height
              - g1.get_window_extent(rend).height) / fig.dpi
    g1.remove()
    g2.remove()
    fp = FontProperties(family=["Inter", "DejaVu Sans"], size=100)
    max_ink_in = 0.0
    for lab in ax.get_yticklabels():
        lines = lab.get_text().split("\n")
        bbs = [TextPath((0, 0), ln, prop=fp).get_extents() for ln in lines]
        # gap_in converts to em with 72 / TS_Y_TICK. [C155]
        ink_em = (bbs[0].y1 / 100 + max(0.0, -bbs[1].y0 / 100)
                  + gap_in * 72 / TS_Y_TICK)
        max_ink_in = max(max_ink_in, ink_em * TS_Y_TICK / 72.0)
    left_in = (ax.get_window_extent(rend).x0
               - min(t.get_window_extent(rend).x0
                     for t in ax.get_yticklabels() if t.get_text())) / fig.dpi
    room = row_in - max_ink_in
    print(f"  y labels (2 lines, 0 deg): left margin {left_in:.3f} in, "
          f"row pitch {row_in:.3f} in, ink {max_ink_in:.3f} in -> "
          f"neighbour clearance {room:+.3f} in -> "
          f"{'FITS' if room >= 0 else 'OVERLAPS'}")

    if annotated:
        title = fig.text(0.03, 1.0 - 0.05 / fig_h,
                         "Read-latency breakdown, I-state line — four topologies",
                         fontsize=TS_TITLE, color=INK, fontweight="semibold",
                         ha="left", va="top")
        foot = fig.text(0.03, 0.012,
                 "* GDir Lkup 67 = canon H_dram (event_latency.md §5 row 7-10), the SF-miss home memory read.\n"
                 "  NAME CAVEAT: the segment is the WHOLE home memory service (M2M + iMC + DRAM media + directory\n"
                 "  read); the DIRECTORY part is 0 ns incremental — the 2 bits ride the same DRAM data/ECC access.\n"
                 "  It is drawn at canon on all four bars; what each path actually exposed (I corner minus its\n"
                 "  S-state twin) is 70 / 100 / 51 / 55 — a far home hides ~16 ns of it behind the UPI leg, and\n"
                 "  the near-home device bar pays ~30 ns more (the closed device-DRAM residual: the mesh route to\n"
                 "  the fixed CXL-bridge tile). CXL Cross 168 = (S1.S1_S.CXL_R-nc 310) − (HMC Lkup 120) − (TOR 22),\n"
                 "  run-internal; HMC Lkup 120 = the device self-hit endpoint; HMC Fill 127 = shared − nc.\n"
                 "  UPI = canon 64. The core pipeline stall (22) and the L1/L2 lookup (3) are\n"
                 "  excluded from the bar AND from the total: 117→92, 537→534, 178→153, 592→589 (not drawn).\n"
                 "  STATISTIC: the host bars are the median of per-op TSC samples; the device bars are per-BATCH\n"
                 "  MEANS — the generator times 64 lines as one task and reports cycles/64.\n"
                 "  Run: results/cacheline_state_lat_20260615_new_s_construction",
                 fontsize=TS_FOOT, color=INK2, va="bottom")

        # TS_TITLE and TS_FOOT are ceilings. [C156]
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        for artist, box_h in ((title, title_h), (foot, foot_h)):
            bb = artist.get_window_extent(rend)
            avail_w = FIG_W - bb.x0 / fig.dpi - 0.06
            k = min(avail_w / (bb.width / fig.dpi),
                    (box_h - 0.04) / (bb.height / fig.dpi), 1.0)
            if k < 1.0:
                artist.set_fontsize(artist.get_fontsize() * k)

    # Canvas width frozen; height is the float's (paper) or grows (combined). [C157]
    if not annotated:
        # The width is frozen on every render. [C158]
        assert round(FIG_W, 4) == FIG_W_DESIGN, (
            f"canvas width {FIG_W} in != the frozen {FIG_W_DESIGN} in "
            f"(PLOT_STYLE.md s1b)")
        if combined:
            want_h = round(PLOT_H + (max(0, len(bars) - 4)
                                     + (HEADROOM - HEADROOM_BASE)) * ROW_IN, 4)
            assert round(fig_h, 4) == want_h, (
                f"canvas {FIG_W} x {fig_h} in != the {FIG_W_DESIGN} x {want_h} "
                f"in that {len(bars)} bars ask for (PLOT_H + (n-4) * ROW_IN)")
            # ONE PITCH FOR EVERY BAR COUNT on the preview, because its canvas
            # absorbs the bars: ~ROW_IN whatever the render.
            assert abs(row_in - ROW_IN) <= ROW_TOL_IN, (
                f"row pitch {row_in:.3f} in is {abs(row_in - ROW_IN):.3f} in "
                f"off ROW_IN {ROW_IN} in for {len(bars)} bars -- the canvas "
                f"rule and the margins disagree")
        else:
            # EVERY PAPER RENDER IS THE FLOAT'S HEIGHT, per path (PAPER_H_IN),
            # the same rule the paper figure asserts.
            assert round(fig_h, 4) == PAPER_H_IN[STYLE][path], (
                f"canvas {FIG_W} x {fig_h} in != the float-derived "
                f"{FIG_W_DESIGN} x {PAPER_H_IN[STYLE][path]} in for Path {path} "
                f"(PAPER_H_IN; PLOT_STYLE.md s1b)")
            # the pitch that height leaves THIS bar count, measured
            want = PAPER_ROW_IN[STYLE].get(path)
            if want is not None:
                assert abs(row_in - want) <= ROW_TOL_IN, (
                    f"row pitch {row_in:.3f} in is {abs(row_in - want):.3f} in "
                    f"off the measured {want} in for Path {path} -- this render "
                    f"would not print at the bar thickness the freeze records")

    # No label may leave the canvas. [C159]
    over = ink_overflow(fig)
    print(f"  ink_overflow: {len(over)} item(s)"
          + ("" if not over else f" -- {over}"))
    assert not over, f"text ink leaves the canvas: {over}"

    fig.savefig(out_path, dpi=300)
    plt.close(fig)
    print(f"wrote {out_path}")
    return wide


def _nt_res_cols(b):
    """The NT bars' five residency columns: the S1 entry and the OTHER
    socket's nested entry (2026-09-05), from data/nt_bars.csv."""
    nn = b.get("nested_res_ns")
    if nn is None:
        return (f"{b['nt_res_ns']:.0f}", f"{b['nt_res_ns']:.1f}", "",
                b["nt_res_at"], b.get("source_run", ""))
    return (f"{b['nt_res_ns']:.0f}/{nn:.1f}", f"{b['nt_res_ns']:.1f}",
            f"{nn:.1f}", f"{b['nt_res_at']} | nested {b['nested_res_at']}",
            f"{b.get('source_run', '')} + {b.get('nested_run', '')}")


def write_data_csv(bars, wide):
    os.makedirs(HERE / "data", exist_ok=True)
    p = HERE / "data" / "segments_drawn.csv"
    with open(p, "w", newline="") as fh:
        w = csv.writer(fh, lineterminator="\n")
        # The CSV's measured / drawn_ns columns. [C160]
        w.writerow(["bar", "path", "corner", "frame", "source_run", "bucket",
                    "ns", "drawn_ns", "parallel", "model_total", "measured",
                    "residual", "dropped_ns", "measured_full",
                    "tor_res_ns", "tor_res_req_ns", "tor_res_home_ns",
                    "tor_res_at", "tor_res_run"])
        for b in bars:
            # An undivided bar draws no segment: drawn_ns stays empty. [C161]
            undivided = (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model"))
            # wide.get: a partial render leaves the other half's columns empty. [C162]
            rows = [(k, ns,
                     ("" if undivided or ns not in wide
                      else f"{wide[ns]:.0f}"), 0)
                    for k, ns in b["segs"]]
            rows += [(k, ns, ("" if undivided or ns not in wide
                              else f"{wide[ns] / 2.0:.0f}"), 1)
                     for k, ns in b["par"]]
            # parallel = 2: a branch-strip leg, never summed. [C163]
            _pd = b.get("_par_drawn", {})
            rows += [(k, ns, ("" if undivided or ns not in wide
                              else f"{_pd.get(('hidden', i), wide[ns]):.0f}"), 2)
                     for i, (k, ns) in enumerate(b.get("hidden", []))]
            # parallel = 3 marks a SUB-STRIP: a span over the second half of
            # a segment (its drawn_ns is that half-width), never summed.
            rows += [(k, ns, ("" if undivided else
                              f"{(b['seg_x'][f] - b['seg_x'][f - 1]) / 2.0:.0f}"), 3)
                     for f, k, ns in b.get("under", [])]
            # parallel = 4: a beside leg, never summed. [C164]
            rows += ([(k, ns, ("" if undivided or ns not in wide else
                               f"{_pd.get(('beside', i), wide[ns]):.0f}"), 4)
                      for i, (_, k, ns) in enumerate(b.get("beside", []))]
                     + [(k, ns, ("" if undivided or ns not in wide else
                                 f"{_pd.get(('beside_hidden', i), wide[ns]):.0f}"), 4)
                        for i, (_, k, ns) in enumerate(b.get("beside_hidden", []))])
            # A no-model bar gets one `measured_only` row. [C165]
            if not rows:
                assert b.get("no_model"), f"{label(b)}: no rows and no reason"
                rows = [("measured_only", b["meas"], f"{b['meas']:.0f}", 0)]
            for key, ns, drawn, par in rows:
                w.writerow([label(b), b["path"], b["corner"], b["frame"],
                            b.get("source_run", SOURCE_RUN),
                            key, f"{ns:.0f}", drawn, par,
                            "" if b.get("no_model") else f"{b['model']:.0f}",
                            f"{b['meas']:.0f}",
                            "" if b.get("no_model") else f"{b['resid']:+.0f}",
                            f"{b['dropped_ns']:.0f}",
                            f"{b['meas_full']:.0f}",
                            *(_nt_res_cols(b) if b.get("nt_res_ns") is not None
                              else (tor_res_text(label(b)).strip(" []"),
                                    *_tor_res_cols(label(b)),
                                    TOR_RES[label(b)][1] if label(b) in TOR_RES else "",
                                    TOR_RES_RUNS.get(label(b), TOR_RES_RUN) if label(b) in TOR_RES else ""))])
    print(f"wrote {p}")


def main():
    # Inter Medium everywhere, with an explicit fallback. [C166]
    plt.rcParams["font.family"] = ["Inter", "DejaVu Sans"]
    plt.rcParams["font.weight"] = "medium"
    plt.rcParams["axes.labelweight"] = "medium"
    plt.rcParams["axes.titleweight"] = "medium"
    # USENIX rejects Type 3; 42 embeds the TrueType outlines instead
    plt.rcParams["pdf.fonttype"] = 42
    plt.rcParams["ps.fonttype"] = 42

    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--path", default="all", choices=["all", "both", "2", "4"],
                    help="'all' (default) renders the combined figure AND the "
                         "two per-path ones; 'both' only the combined; '2' / "
                         "'4' only that half")
    # The two cuts: `paper` ships, `research` writes _research files. [C167]
    ap.add_argument("--style", default="both",
                    choices=["both", "research", "paper"],
                    help="'both' (default) renders each per-path figure twice: "
                         "the paper cut as breakdown_resid_p<N>.pdf and the "
                         "working cut as breakdown_resid_p<N>_research.pdf")
    a = ap.parse_args()
    want = {"all": [(2, 4), (2,), (4,)], "both": [(2, 4)],
            "2": [(2,)], "4": [(4,)]}[a.path]
    styles = ["research", "paper"] if a.style == "both" else [a.style]

    # drawn = the rendered bar length, same in both cuts. [C168]
    wide, wide_csv, combined = None, None, None
    for style in styles:
        set_style(style)
        for paths in want:
            # The combined sheet is a working preview, research cut only. [C169]
            if style == "paper" and len(paths) == 2:
                continue
            bars = load_bars(paths)
            stem = ("breakdown_resid_p24" if len(paths) == 2
                    else f"breakdown_resid_p{paths[0]}"
                         + ("_research" if style == "research" else ""))
            print(f"\n=== {stem}  [{style} cut]: {len(bars)} bars ===")
            # PNG + PDF only. [C170]
            for ext in ("png", "pdf"):
                wide = draw(bars, HERE / f"{stem}.{ext}", annotated=False,
                            combined=len(paths) == 2)
            if style == "research" and len(paths) == 2:
                # The frozen CSV is the research cut's. [C171]
                combined, wide_csv = bars, wide

    # The CSV and the audit table always cover all eight bars. [C172]
    if combined is None:
        print("\n(no combined research render in this run -- "
              "data/segments_drawn.csv left as it was)")
        return
    print(f"\ndropped from every bar: {' + '.join(DROPPED)}")
    # THE BOOKKEEPING TABLE (work order rule 2: print it before the figure is
    # believed).
    print(f"{'bar':<21}{'path':>5}{'full':>6}{'drop':>6}{'meas':>6}"
          f"{'model':>7}{'resid':>7}{'drawn':>7}")
    for b in combined:
        # A NO-MODEL BAR PRINTS DASHES, never a 0 that reads as "the model
        # says zero".  Its measurement is the only quantity it has.
        mdl = "--" if b.get("no_model") else f"{b['model']:.0f}"
        res = "--" if b.get("no_model") else f"{b['resid']:+.0f}"
        print(f"{label(b):<21}{b['path']:>5}{b['meas_full']:>6.0f}"
              f"{b['dropped_ns']:>6.0f}{b['meas']:>6.0f}{mdl:>7}"
              f"{res:>7}{b['drawn']:>7.0f}"
              + ("  (model: author's hypothesis, ../hypothesis_provenance.json)" if b.get("hyp") else "")
              + ("  (Own 18 withdrawn: DROPPED_BUCKETS)" if b.get("dropped_buckets") else ""))
    # Per-segment account for the four write bars. [C173]
    print("\nwrite bars, segment by segment:")
    for b in combined:
        if b["kind"] != "W":
            continue
        if b.get("no_model"):
            print(f"  {label(b):<21} (no model -- see NT_CSV)")
            if b.get('nt_res_ns') is None:
                print(f"  measured {b['meas']:.0f}; TOR residency unavailable")
                continue
            print(f"  {'':<12} measured {b['meas']:.0f} ns, drawn undivided; "
                  f"TOR residency {b['nt_res_ns']:.0f} ns "
                  f"({b['nt_res_at']}), an observation beside the bar and "
                  f"never a segment of it")
            continue
        segs = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in b["segs"])
        print(f"  {label(b):<21} {segs}")
        print(f"  {'':<12} model {b['model']:.0f}  measured {b['meas']:.0f}  "
              f"unexplained {b['meas'] - b['model']:+.0f}  "
              f"({b['meas_full']:.0f} full - {b['dropped_ns']:.0f})")
        if b.get("nt_res_ns") is not None:
            print(f"  {'':<12} nested TOR marks: requester {b['nt_res_ns']:.1f} ns "
                  f"({b['nt_res_at']}) solid, level 2, from the middle of the "
                  f"first TOR Insertion; other socket {b['nested_res_ns']} ns "
                  f"({b['nested_res_at']}) dashed, level 1, from the end of "
                  f"the first UPI Cross"
                  + (f" -- as two marks, {b['nested_rrq_ns']} at the end of "
                     f"the first UPI Cross and {b['nested_wbq_ns']} at the end "
                     f"of the third" if b.get("nested_wbq_ns") is not None
                     else ""))
        for fork, legs in b.get("hidden_groups", []):
            hid = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in legs)
            print(f"  {'':<12} branch strip, from the end of segment "
                  f"{fork}: {hid} = "
                  f"{sum(ns for _, ns in legs):.0f} ns, in parallel; "
                  f"not in the model total")
        for f, k, ns in b.get("under", []):
            print(f"  {'':<12} sub-strip: {BUCKET[k][0]} {ns:.0f} over the second "
                  f"half of segment {f} ({BUCKET[b['segs'][f - 1][0]][0]} "
                  f"{b['segs'][f - 1][1]:.0f}); not in the model total")
        for f, k, ns in b.get("beside", []):
            print(f"  {'':<12} beside: {BUCKET[k][0]} {ns:.0f} beside segment {f} "
                  f"({BUCKET[b['segs'][f - 1][0]][0]} {b['segs'][f - 1][1]:.0f}); "
                  f"in parallel, not in the model total")
        for f, k, ns in b.get("beside_hidden", []):
            hk, hns = b["hidden"][f - 1]
            print(f"  {'':<12} beside: {BUCKET[k][0]} {ns:.0f} beside hidden leg {f} "
                  f"({BUCKET[hk][0]} {hns:.0f}); in parallel, not in the model total")
    write_data_csv(combined, wide_csv)


if __name__ == "__main__":
    main()
