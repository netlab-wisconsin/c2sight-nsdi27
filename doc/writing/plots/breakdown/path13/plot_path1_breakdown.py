#!/usr/bin/env python3
"""breakdown_resid_p13 - Path 1 / Path 3 with the residual drawn on the bar.

The data half of the Path 1 / Path 3 latency breakdown, and its RESEARCH cut.
  * Data: the bars (build_bars, load_fwd_bars, load_write_bars, all_bars), the
    shared BUCKET table (name, colour, hatch, digit ink), the author's
    hypothesis chains (load_hypothesis / apply_hypothesis) and the TOR
    residencies (TOR_RES).  path1/breakdown/render_ldir_breakdown.py imports
    these to draw the PAPER cut (breakdown_resid_p1).
  * Drawing: draw() renders `research` (model carried out to the measurement:
    red residual block, measured tick, end label) and the older `paper` style
    of this module (set_style).

data/ is a byte copy of path1/breakdown's freeze (../sync_data.py); nothing
is re-measured here.

Usage:  python3 plot_path1_breakdown.py            # all three renders
        python3 plot_path1_breakdown.py --path 1   # just the Path-1 pair [C1]
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import statistics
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
RUN = REPO / "results/cacheline_state_lat_20260615_new_s_construction"
FWD = HERE / "data" / "fwd_segments.csv"        # the two Path-3 READ bars
WRT = HERE / "data" / "write_segments.csv"      # all four WRITE bars
FRAME = {"S1.S0_M.S1_R": "host TSC", "S1.S0_M.CXL_R-shared": "device clock",
         "S1.S1_M.S1_R": "host TSC", "S1.S1_M.CXL_R-shared": "device clock",
         # the RdOwn read bars (user 2026-09-03), June sweep, both paths
         "S1.S1_M.CXL_R-owned": "device clock",
         "S1.S0_M.CXL_R-owned": "device clock",
         # the RdCurr read bars (user 2026-09-07: "breakdown 没做 rdcurr 的")
         "S1.S1_M.CXL_R-nc": "device clock",
         "S1.S0_M.CXL_R-nc": "device clock"}
# Which run each bar's MEASURED total comes from; model segments are shared. [C2]
SOURCE_RUN = {"IntraC R": "cacheline_state_lat_20260615_new_s_construction",
              "InterD RdShared": "cacheline_state_lat_20260615_new_s_construction",
              "InterC R": "fwd_hitme_breakdown/20260828_0630",
              "InterC/D RdShared": "fwd_hitme_breakdown/20260828_0630",
              "IntraC W": "cacheline_state_lat_20260615_new_s_construction",
              "InterC W": "cacheline_state_lat_20260615_new_s_construction",
              # RdOwn read bars: the June sweep on both paths. [C3]
              "InterD RdOwn": "cacheline_state_lat_20260615_new_s_construction",
              "InterC/D RdOwn": "cacheline_state_lat_20260615_new_s_construction",
              # RdCurr read bars: Path 1 from June, Path 3 from the August fwd_hitme run. [C4]
              "InterD RdCurr": "cacheline_state_lat_20260615_new_s_construction",
              "InterC/D RdCurr": "fwd_hitme_breakdown/20260828_0630"}
# D8c: the three device write opcodes, all from the same June sweep.
for _op in ("ItoMWr", "WOWrInvF", "RdOwnNoData"):
    for _req in ("InterD", "InterC/D"):
        SOURCE_RUN[f"{_req} {_op}"] = \
            "cacheline_state_lat_20260615_new_s_construction"

# Palette: one family for the path1 set, shared with path2/breakdown. [C5]
INK2 = "#52514e"
MUTED = "#898781"
BASE = "#c3c2b7"

# The residual mark: white fill + red hatch + red edge, on every bar. [C6]
RESID_INK = "#d03b3b"
RESID_HATCH = {"over": "///", "under": "..."}
RESID_LW = 1.2          # design canvas, i.e. 0.6 pt printed

# The TOR residency, drawn as a span from the first TOR insertion's midpoint. [C7]
RES_INK = "#000000"
# Residency line weight and cap size (grown 2026-09-05 night). [C8]
RES_LW = 2.6            # design canvas, i.e. 1.3 pt printed
RES_CAP = 0.040         # rows, half the end cap
# RES_OFF = RES_CAP + STRIP_GAP: the cap sits as far off the bar as a strip. [C9]
RES_OFF = 0.054         # rows, the line's height above the bar's top edge

BUCKET = {
    # key: (label for legend, fill, hatch, text-ink-on-fill)
    "frame":  ("CoreStall", "#eceae4", "//", INK2),
    "fe":     ("L1/L2Lkup", "#eceae4", None, INK2),
    "upi":    ("UPICross", "#d0784c", None, "white"),
    # The 22 ns segment is a request-class CHA visit: TORPipe (renamed 2026-09-01). [C10]
    "tor":    ("TORPipe", "#75327f", None, "white"),
    # LDirLkup: strip-only, under the first half of every TOR insertion visit. [C11]
    "uncore": ("LDirLkup", "#2a9d67", None, "white"),
    # No LLC-lookup bucket (removed 2026-09-01); RDirLkup is a strip. [C12]
    "rdir":   ("RDirLkup", "#e380a9", None, "white"),
    # The snoop: the whole holder-side round trip, canon 38 ns, one segment. [C13]
    "snp":    ("Snp", "#7d5600", None, "white"),
    # The two device-internal segments: HMC lookup (120) and install (127). [C14]
    "hmc_rd": ("HMCMiss", "#003b75", None, "white"),
    "hmc_fill": ("DevOp", "#6c56b2", None, "white"),
    # DevOp: the device-side tail of a push write. [C15]
    "push":   ("DevOp", "#6c56b2", None, "white"),
    # The segments only WOWrInvF / RdOwnNoData write bars draw. [C16]
    "mem_wr":      ("GDirUpd", "#29261f", None, "white"),
    # HMC Install: the device installs the line, sends no data (canon 85). [C17]
    "hmc_install": ("DevOp", "#6c56b2", None, "white"),
    # GDir Update: the home's memory write after the far holder answers (canon 50). [C18]
    "gdir_upd":    ("GDirUpd", "#29261f", None, "white"),
    # The NC hypothesis buckets (2026-09-04, this directory only). [C19]
    "hmc_miss":    ("HMCMiss", "#003b75", None, "white"),
    # dev_snp: the device answering a host snoop (used only by the Rd2 bar). [C20]
    "dev_snp":     ("DevOp", "#6c56b2", None, "white"),
    # data_fwd: one bucket key and one legend name on both twin panels. [C21]
    "data_fwd":    ("Routing", "#00949b", None, "white"),
    # comp: a CHA's completion pass after the response it waited for. [C22]
    "comp":        ("Routing", "#00949b", None, "white"),
    "extcmp":      ("DevOp", "#6c56b2", None, "white"),
    # the CXL crossing takes the DARK warm slot: it is the dominant leg of
    # both device bars, and a dark block is what says so.
    "link":   ("CXLCross", "#7f2117", None, "white"),
    # The home's memory access: strip-only in this figure. [C23]
    "gdir":   ("GDirLkup", "#59554a", None, "white"),
    # HitMe lookup: GDir strip's colour, told apart by the hatch. [C24]
    "hitme":  ("HitMeLkup", "#50bfbe", None, "white"),
}
# Hatch ink per bucket, where it is not the family's white. [C25]
HATCH_INK = {}
# Path 1 partial-write events; durations are model assumptions. [C26]
BUCKET.update({
    "rmw_rd": ("MemRd", BUCKET["gdir"][1], None, "white"),
    "dirty_wb": ("MemWr", BUCKET["mem_wr"][1], None, "white"),
    "partial_wr": ("MemWr", BUCKET["mem_wr"][1], None, "white"),
    "partial_prep": BUCKET["push"],
    "go_retire": BUCKET["extcmp"],
})
# The legend is laid out 3-3-4 by rows, as two legend artists. [C27]
LEGEND_TOP = ["tor", "uncore", "hmc_miss", "gdir", "hitme", "hmc_fill",
              "upi", "link", "snp",
              # dev_snp collapses into the DevOp entry. [C28]
              "dev_snp"]
# Fourteen entries: GDir Update joins the bottom block (ncol 3). [C29]
LEGEND_BOT = ["push", "mem_wr", "hmc_install", "gdir_upd", "rdir",
              "comp", "data_fwd", "extcmp", "rmw_rd", "dirty_wb", "partial_wr",
              "partial_prep", "go_retire"]

# Buckets taken OUT of the figure: out of the legend, the bar and the total. [C30]
DROPPED = ("frame", "fe")

# The RdOwnNoData bar (withdrawn 2026-09-03, back 2026-09-09). [C31]
DROPPED_OPCODES = ()
# RdOwnNoData back on both cuts (2026-09-09). [C32]


def dropped_opcodes():
    """The opcodes THIS cut leaves out.  The paper cut dropped RdOwnNoData
    from 2026-09-03 to 2026-09-09 (DROPPED_OPCODES); the research cut never
    obeys the tuple -- it is the audit sheet and draws every priced bar.  Both
    draw everything now; the switch stays for the next bar the paper drops."""
    return () if STYLE == "research" else DROPPED_OPCODES

# WOWrInvF bars are not split: one block at the measured length. [C33]
UNEXPLAINED_OPCODES = ()
UNEXPLAINED_TEXT = "unexplained"
UNEXPLAINED_FILL = BASE

# The y tick's second line: display names for the D2H opcodes. [C34]
OPCODE_DISPLAY = {"RdShared": "RdS", "RdOwn": "RdO", "RdCurr": "RdC",
                  "RdOwnNoData": "RdOND",
                  "WrInv": WRITE_ABBREVIATIONS["WrInv"], "WOWrInv": WRITE_ABBREVIATIONS["WOWrInv"],
                  "ItoMWr": WRITE_ABBREVIATIONS["ItoMWr"], "WOWrInvF": WRITE_ABBREVIATIONS["WOWrInvF"], "NTW": "NT W", "NTWF": "NTWF"}


def load_medians() -> dict[str, float]:
    meas = {}
    for f in ("chart_S_R.csv", "chart_E_R.csv", "chart_M_R.csv"):
        with open(RUN / "chart" / f, newline="") as fh:
            for row in csv.DictReader(fh):
                try:
                    meas[row["corner"]] = float(row["median_ns"])
                except (KeyError, ValueError):
                    continue
    return meas


def build_bars(meas):
    """The two PATH-1 bars: the holder is a core on the HOME socket. [C35]"""
    # Canon event values; the CHA visit is drawn at the uniform 22. [C36]
    t_floor, t_fe, t_llc = 22, 3, 22
    # canon event 21 T_edwn: the snoop round trip to a holder core (the 26-38
    # transport bundle; canonical mid-range sample 38).
    t_edwn = 38

    d_int = meas["S1.CXL_E.CXL_R-nc"]                                    # 120
    # CXL link RT: the no-install read minus the device endpoint and the last host visit. [C37]
    link = meas["S1.S1_S.CXL_R-nc"] - d_int - t_llc                      # 168
    # The M-holder bar's install, from its own family: 477 - 350 = 127. [C38]
    install_m = (meas["S1.S1_M.CXL_R-shared"]
                 - meas["S1.S1_M.CXL_R-nc"])                             # 127
    snoop_in_canon = meas["S1.S1_E.CXL_R-nc"] - meas["S1.S1_S.CXL_R-nc"]  # 37

    print("run-internal differentials:")
    print(f"  HMC lookup = {d_int:.0f}   CXL link RT = {link:.0f}   "
          f"HMC fill = {install_m:.0f}")
    # the four this-run witnesses of the canon t_edwn = 38 drawn on all four
    # bars (all holder deltas over the snoop-free clean-S twin)
    print(f"  on-die snoop deltas vs canon {t_edwn}: "
          f"host M−S = {meas['S1.S1_M.S1_R'] - meas['S1.S1_S.S1_R']:.0f}, "
          f"host E−S = {meas['S1.S1_E.S1_R'] - meas['S1.S1_S.S1_R']:.0f}, "
          f"device-path M−S = "
          f"{meas['S1.S1_M.CXL_R-nc'] - meas['S1.S1_S.CXL_R-nc']:.0f}, "
          f"device-path E−S = {snoop_in_canon:.0f}")

    bars = [
        # A sibling core holds the line dirty: the home CHA snoops it (canon 38). [C39]
        dict(name="IntraC", kind="R", opcode="R", bar="IntraC R",
             path=1, corner="S1.S1_M.S1_R",
             frame="host TSC",
             segs=[("frame", t_floor), ("fe", t_fe), ("tor", t_llc),
                   ("snp", t_edwn)],
             meas_raw=meas["S1.S1_M.S1_R"]),
        # Same story, requested by the device; the residual is not circular. [C40]
        dict(name="InterD", kind="R", opcode="RdShared", bar="InterD RdShared",
             path=1, corner="S1.S1_M.CXL_R-shared",
             frame="device clock",
             segs=[("fe", t_fe), ("hmc_rd", d_int), ("link", link),
                   ("tor", t_llc), ("snp", t_edwn),
                   ("hmc_fill", install_m)],
             meas_raw=meas["S1.S1_M.CXL_R-shared"]),
        # The RdOwn read bar: the RdShared recipe, no new segment. [C41]
        dict(name="InterD", kind="R", opcode="RdOwn", bar="InterD RdOwn",
             path=1, corner="S1.S1_M.CXL_R-owned",
             frame="device clock",
             segs=[("fe", t_fe), ("hmc_rd", d_int), ("link", link),
                   ("tor", t_llc), ("snp", t_edwn),
                   ("hmc_fill", install_m)],
             meas_raw=meas["S1.S1_M.CXL_R-owned"]),
        # The RdCurr read bar: the RdShared recipe with no install. [C42]
        dict(name="InterD", kind="R", opcode="RdCurr", bar="InterD RdCurr",
             path=1, corner="S1.S1_M.CXL_R-nc",
             frame="device clock",
             segs=[("fe", t_fe), ("hmc_rd", d_int), ("link", link),
                   ("tor", t_llc), ("snp", t_edwn)],
             meas_raw=meas["S1.S1_M.CXL_R-nc"]),
    ]
    for b in bars:
        # DROPPED comes off both the drawn segments and the measured total. [C43]
        b["dropped_ns"] = sum(ns for k, ns in b["segs"] if k in DROPPED)
        b["segs"] = [(k, ns) for k, ns in b["segs"] if k not in DROPPED]
        full = b.pop("meas_raw")
        b["meas_full"] = {"GDir": full}
        b["meas"] = {"GDir": full - b["dropped_ns"]}
        b["model"] = sum(ns for _, ns in b["segs"])
        b["resid"] = {"GDir": b["model"] - b["meas"]["GDir"]}
        # One measurement per bar: these corners have no HitMe regime. [C44]
        b["strips"] = False
    return bars, dict(hmc_rd=d_int, link=link, hmc_fill=install_m)


def load_fwd_bars(derived):
    """The two PATH-3 bars, from the reducer's frozen data/fwd_segments.csv. [C45]"""
    raw = {}
    with open(FWD, newline="") as fh:
        for r in csv.DictReader(fh):
            b = raw.setdefault(r["bar"], dict(corner=r["corner"],
                    frame=FRAME[r["corner"]], segs=[], par=[],
                    model=float(r["model"]), meas=float(r["measured"]),
                    resid=float(r["residual"]),
                    dropped_ns=float(r["dropped_ns"]),
                    meas_full=float(r["measured_full"])))
            (b["par"] if r["parallel"] == "1" else b["segs"]).append(
                (r["bucket"], float(r["ns"])))
    bars = []
    for name in ("InterC", "InterC/D"):
        g, h = raw[name + " GDir"], raw[name + " HitMe"]
        # The two regimes must draw the same serial path; asserted. [C46]
        assert g["segs"] == h["segs"], (
            f"{name}: GDir and HitMe no longer draw the same series segments "
            f"({g['segs']} vs {h['segs']}) -- they cannot share a bar")
        assert g["model"] == h["model"], (
            f"{name}: model totals differ ({g['model']} vs {h['model']})")
        assert [k for k, _ in g["par"]] == ["gdir"] and not h["par"], (
            f"{name}: expected one parallel row (gdir) on the GDir variant and "
            f"none on the HitMe variant, got {g['par']} / {h['par']}")
        # the device bar is named by its opcode (2026-09-03, see build_bars)
        op = "RdShared" if name == "InterC/D" else "R"
        bars.append(dict(name=name, kind="R", opcode=op, bar=f"{name} {op}",
                         path=3, corner=g["corner"],
                         frame=g["frame"], segs=g["segs"], model=g["model"],
                         strips=True,
                         # the reducer's parallel row, bucket "gdir": the
                         # home's memory access, drawn as the flat strip.
                         gdir_ns=g["par"][0][1], dropped_ns=g["dropped_ns"],
                         meas={"GDir": g["meas"], "HitMe": h["meas"]},
                         resid={"GDir": g["resid"], "HitMe": h["resid"]},
                         meas_full={"GDir": g["meas_full"],
                                    "HitMe": h["meas_full"]}))
    # The June and August runs must agree on every shared segment. [C47]
    aug = dict(bars[1]["segs"])
    for bucket, want in derived.items():
        assert aug[bucket] == want, (
            f"the June sweep and the August fwd_hitme_breakdown run disagree "
            f"on {bucket}: {want} (Path 1) vs {aug[bucket]} (Path 3)")
    return bars


def label(b):
    """The bar's name as the figure, the CSV and the audit table spell it. [C48]"""
    return b["bar"]


def load_write_bars(derived):
    """The eight WRITE bars, from the frozen data/write_segments.csv. [C49]"""
    raw, order = {}, []
    with open(WRT, newline="") as fh:
        for r in csv.DictReader(fh):
            if r["opcode"] in dropped_opcodes():   # see DROPPED_OPCODES
                continue
            if r["bar"] not in raw:
                order.append(r["bar"])
                raw[r["bar"]] = dict(
                    requester=r["requester"], opcode=r["opcode"],
                    path=int(r["path"]), corner=r["corner"], frame=r["frame"],
                    segs=[], par=[], model=float(r["model"]),
                    meas=float(r["measured"]),
                    resid=float(r["residual"]), dropped_ns=float(r["dropped_ns"]),
                    meas_full=float(r["measured_full"]))
            # parallel = 1 is a STRIP (D8d: the Mem Wr strip under a WOWrInvF
            # bar); it hangs under the bar and never sums into the model.
            (raw[r["bar"]]["par"] if r["parallel"] == "1"
             else raw[r["bar"]]["segs"]).append((r["bucket"], float(r["ns"])))
    bars = []
    for name in order:
        b = raw[name]
        assert abs(sum(ns for _, ns in b["segs"]) - b["model"]) < 1e-9, (
            f"{name}: the frozen segments do not sum to the frozen model")
        d = dict(b["segs"])
        for bucket, want in derived.items():
            if bucket in d:
                assert d[bucket] == want, (
                    f"{name}: the frozen write bar and the June read bars "
                    f"disagree on {bucket}: {want} vs {d[bucket]}")
        bars.append(dict(name=b["requester"], kind="W", opcode=b["opcode"],
                         bar=name, path=b["path"],
                         corner=b["corner"], frame=b["frame"], segs=b["segs"],
                         par=b["par"], model=b["model"], strips=False,
                         dropped_ns=b["dropped_ns"],
                         meas={"GDir": b["meas"]}, resid={"GDir": b["resid"]},
                         meas_full={"GDir": b["meas_full"]}))
    return bars


# The author's hypothesis chains (2026-09-04): seven bars draw them. [C50]
HYP_CSV = HERE.parent / "hypothesis_segments.csv"


# HMC lookup 120 and miss 80 are drawn as one block (2026-09-05). [C51]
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


# The 200 ns HMC head is off the paper cut (2026-09-06); the caption states it. [C52]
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
    """{(bar, path): {"crit": [(bucket, ns)...], "hidden": [...], "fork_after",
    "corner"}} for the bars of `paths`, from ../hypothesis_segments.csv."""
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
                crit=[], hidden=[], under=[], beside=[], beside_hidden=[],
                fork_after=None, corner=r["corner"]))
            if r["branch"] == "under":
                # A sub-strip over the second half of segment `fork_after`. [C53]
                assert r["fork_after"], f"{r['bar']}: an under row needs fork_after"
                d["under"].append((int(r["fork_after"]), r["bucket"], float(r["ns"])))
                continue
            if r["branch"] in ("beside", "beside_hidden"):
                # A leg drawn beside another (beside / beside_hidden). [C54]
                assert r["fork_after"], f"{r['bar']}: a {r['branch']} row needs fork_after"
                d[r["branch"]].append((int(r["fork_after"]), r["bucket"], float(r["ns"])))
                continue
            d[r["branch"]].append((r["bucket"], float(r["ns"])))
            if r["fork_after"]:
                d["fork_after"] = int(r["fork_after"])
    for k, d in out.items():
        _merge_hmc_head(d)
        d["head_ns"] = 0.0
        if STYLE == "paper":
            _drop_hmc_head(d)
        assert d["crit"], f"{k}: no critical chain"
        assert (not d["hidden"]) or d["fork_after"], \
            f"{k}: a hidden branch needs fork_after"
    return out


def apply_hypothesis(order, paths):
    """Swap the hypothesis chain into every bar of `order` the file names."""
    hyp = load_hypothesis(paths)
    seen = set()
    for b in order:
        h = hyp.get((b["bar"], b["path"]))
        if h is None:
            continue
        seen.add((b["bar"], b["path"]))
        assert h["corner"] == b["corner"], (b["bar"], h["corner"], b["corner"])
        b["segs"] = list(h["crit"])
        b["par"] = []                    # Mem Wr is IN the chain, not a strip
        b["model"] = sum(ns for _, ns in b["segs"])
        # The dropped HMC head comes off the measurement too. [C55]
        if h["head_ns"]:
            b["dropped_ns"] = b.get("dropped_ns", 0.0) + h["head_ns"]
            b["meas"] = {k: m - h["head_ns"] for k, m in b["meas"].items()}
        # the CSV's sign, model - measured, for every regime the bar carries
        b["resid"] = {k: b["model"] - m for k, m in b["meas"].items()}
        b["presplit"] = True
        b["hyp"] = True
        if h["hidden"]:
            b["hidden"] = list(h["hidden"])
            b["fork_after"] = h["fork_after"]
        if h["under"]:
            b["under"] = list(h["under"])
        if h["beside"]:
            b["beside"] = list(h["beside"])
        if h["beside_hidden"]:
            b["beside_hidden"] = list(h["beside_hidden"])
    missing = set(hyp) - seen
    assert not missing, f"hypothesis rows for bars this figure does not draw: {missing}"


# Canon home memory access the GDir strip shadows, when no gdir row is frozen. [C56]
GDIR_STRIP_NS = 67.0

# The run's own E2 tolerance for the two-regime check. [C57]
REGIME_TOL_NS = 10.0


# Round trips are drawn as two one-way legs (2026-09-03). [C58]
ROUND_TRIPS = ("link", "upi")
DEVICE_TAIL = ("hmc_fill", "hmc_install", "push", "mem_wr")
# HOME_AFTER_SNOOP: a home-side bucket between the snoop answer and the device reply. [C59]
HOME_AFTER_SNOOP = ("gdir_upd",)


def split_round_trips(segs):
    out, owed = [], []
    for k, ns in segs:
        if k in DEVICE_TAIL or (k == "link" and owed):
            while owed:
                out.append(owed.pop())
        if k in HOME_AFTER_SNOOP:
            while owed and owed[-1][0] != "link":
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


def all_bars(paths=(1, 3)):
    """The bars, in drawing order (first is drawn on top). [C60]"""
    meas = load_medians()
    p1, derived = build_bars(meas)
    p3 = load_fwd_bars(derived)
    # The Path-3 RdOwn bar, from the June sweep. [C61]
    rs = next(b for b in p3 if b["bar"] == "InterC/D RdShared")
    dropped = 3          # the device bars' drop, as on every device bar here
    full = meas["S1.S0_M.CXL_R-owned"]
    own_segs = [s for s in rs["segs"] if s[0] != "gdir_upd"]
    assert len(own_segs) == len(rs["segs"]) - 1, (
        "the Path-3 RdShared bar no longer carries exactly one GDir Update "
        f"({rs['segs']}); the RdOwn recipe is defined off it")
    own_model = sum(ns for _, ns in own_segs)
    p3.append(dict(name="InterC/D", kind="R", opcode="RdOwn",
                   bar="InterC/D RdOwn", path=3, corner="S1.S0_M.CXL_R-owned",
                   frame="device clock", segs=own_segs,
                   model=own_model, strips=False, dropped_ns=dropped,
                   meas={"GDir": full - dropped},
                   resid={"GDir": own_model - (full - dropped)},
                   meas_full={"GDir": full}))
    # The Path-3 RdCurr bar, from the August run. [C62]
    nc = {}
    with open(HERE / "data" / "fwd_result.csv", newline="") as fh:
        for r in csv.DictReader(fh):
            if r["corner"] == "S1.S0_M.CXL_R-nc" and r["rc"] == "0":
                nc.setdefault(r["m_construct"], []).append(float(r["median_ns"]))
    assert sorted(nc) == ["dram", "fwd"] and all(len(v) == 3 for v in nc.values()), (
        f"data/fwd_result.csv: expected 3 reps of S1.S0_M.CXL_R-nc in each "
        f"of the two --m-construct regimes, got {nc}")
    nc_full = {"GDir": statistics.median(nc["dram"]),
               "HitMe": statistics.median(nc["fwd"])}
    ro = next(b for b in p3 if b["bar"] == "InterC/D RdOwn")
    nc_segs = [s for s in ro["segs"] if s[0] != "hmc_fill"]
    assert len(nc_segs) == len(ro["segs"]) - 1, (
        "the Path-3 RdOwn bar no longer carries exactly one HMC Fill "
        f"({ro['segs']}); the RdCurr recipe is defined off it")
    nc_model = sum(ns for _, ns in nc_segs)
    p3.append(dict(name="InterC/D", kind="R", opcode="RdCurr",
                   bar="InterC/D RdCurr", path=3, corner="S1.S0_M.CXL_R-nc",
                   frame="device clock", segs=nc_segs,
                   model=nc_model, strips=True, gdir_ns=GDIR_STRIP_NS,
                   dropped_ns=dropped,
                   meas={k: v - dropped for k, v in nc_full.items()},
                   resid={k: nc_model - (v - dropped) for k, v in nc_full.items()},
                   meas_full=nc_full))
    order = p1 + p3 + load_write_bars(derived)
    key = {("IntraC", 1): 0, ("InterD", 1): 1,
           ("InterC", 3): 2, ("InterC/D", 3): 3}
    # The order inside one requester: reads first, WOWrInvF last. [C63]
    OPCODE_RANK = {"R": 0, "RdShared": 0, "RdCurr": 1, "RdOwn": 2,
                   "RdOwnNoData": 3,
                   "W": 4, "ItoMWr": 5, "WOWrInvF": 6}
    order.sort(key=lambda b: (b["path"], key[(b["name"], b["path"])],
                              OPCODE_RANK[b["opcode"]]))
    # THE HYPOTHESIS (2026-09-04): every device bar in ../hypothesis_segments.csv
    # takes the author's chain; the Path-3 NC bar also gets its hidden branch.
    apply_hypothesis(order, (1, 3))
    # Every Path-3 bar hangs the four lookup strips (copied where not measured). [C64]
    NO_HOME_LOOKUP = ("ItoMWr", "WOWrInvF", "RdOwnNoData")   # the no-data device writes
    for b in order:
        if b["path"] == 3:
            b["strips"] = True
            b["home_lkup"] = b["opcode"] not in NO_HOME_LOOKUP
    for b in order:
        if not b.get("presplit"):        # the hypothesis legs are one-way already
            b["segs"] = split_round_trips(b["segs"])      # see split_round_trips
    bars = [b for b in order if b["path"] in paths]
    # lo63 NC / NCP on the research cut only (author 2026-09-11: preview
    # "删掉nc和ncp，恢复上次的commit图的样式"; research_plot "不做更改").
    return (update_host_ntw(add_path_bars(bars, paths, STYLE, regime_dict=True),
                            regime_dict=True)
            if STYLE == "research" else bars)


# The single-column plot box: 6.6 x 3.55 in. [C65]
FIG_W = FIG_W_DESIGN
PLOT_H = FIG_H_PAIR
# The row pitch (measured); it decides the combined render's height. [C66]
ROW_IN = 0.572
# Paper renders' pitch is derived from the bar count and asserted. [C67]
ROW_PITCH_IN = {4: 0.572, 6: 0.401, 7: 0.349}   # 7: measured 2026-09-03 (RdOwn bar)
ROW_TOL_IN = 0.012      # the two-pass margin solve lands within this

# Paper renders' height is the float's (PAPER_H_IN). [C68]
PAPER_H_IN = {"paper": {1: 6.4277, 3: 6.3596},
              "research": {1: 7.6277, 3: 7.5596}}
# Paper renders' pitch per path on the float-derived canvas. [C69]
PAPER_ROW_IN = {'research': {1: 0.479, 3: 0.474}, 'paper': {1: 0.670, 3: 0.662}}

# HEADROOM: the empty rows the legend sits in, above the top bar. [C70]
HEADROOM = 2.00
# HEADROOM_BASE moves with HEADROOM so the combined canvas stays. [C71]
HEADROOM_BASE = 0.85
# Bar thickness in rows. [C72]
BAR_H = 0.58

# Lookup strip thickness and the gap above each, in rows. [C73]
STRIP_H, STRIP_GAP = 0.088, 0.014
N_STRIP = 3            # LDir + HitMe + GDir, the deepest stack any bar hangs


def _check_strip_stack():
    """The strip stack must fit in the gap between two rows (1 - BAR_H). [C74]"""
    assert N_STRIP * (STRIP_GAP + STRIP_H) <= 1 - BAR_H - 0.10, (
        f"strip stack {N_STRIP * (STRIP_GAP + STRIP_H):.3f} rows does not fit "
        f"the {1 - BAR_H:.3f}-row gap between two bars with 0.10 rows to spare "
        f"-- thin the strips or thin BAR_H.  (The RESIDENCY mark is checked "
        f"separately, against the band the render MEASURES: see N_BAND.)")




# Type sizes (design canvas). [C75]
TS_SEG = FS_D_ANNOT    # value inside a segment
# The end label: measured total, residual and TOR residency. [C76]
TS_END = TS_SEG
# END_PAD_NS 6 -> 4 (measured, 2026-09-03). [C77]
END_PAD_NS = 4.0       # daylight between the tick (or the block) and the label

# The TOR residency in the end label (Little's law, per request). [C78]
TOR_RES_CSV = HERE / "data/tor_residency.csv"


def _load_tor_res(path):
    """{bar: ((ns, ...), 'class @ CHA')} -- the halves the figure may draw. [C79]"""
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
            # The requester's own socket (on Path 4 not the line's home). [C80]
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
# y tick size (measured, 2026-09-02). [C81]
TS_Y_TICK = FS_D_TICK      # y tick labels (the topology names + the opcode)
TS_AXIS = FS_D_X_AXIS      # x axis title
# Legend size (measured history). [C82]
TS_LEGEND = FS_D_LEGEND
# Group names use the value-label size. [C83]
TS_GROUP = FS_D_INPLOT
TS_TITLE = 24      # annotated render only
TS_FOOT = 24

# y tick labels: two horizontal lines. [C84]
Y_LABEL_LS = 1.0

# Every segment has a label-fit minimum width. [C85]
SEG_PAD_NS = 3.0      # label ink must clear the segment edges by this much
# X_MAX: the x limit in axis ns (measured history). [C86]
X_MAX = 2000
X_TICK_MAX = 1600
# The x tick step is per cut (2026-09-08). [C87]
X_TICK_STEP = 400

# The two cuts: `research` and `paper`. [C88]
STYLE = "research"
_STYLE_KEYS = ("HEADROOM", "BAR_H", "STRIP_H", "STRIP_GAP",
               "RES_LW", "RES_CAP", "RES_OFF",
               "TS_SEG", "TS_Y_TICK", "TS_LEGEND",
               "X_MAX", "X_TICK_MAX", "X_TICK_STEP", "SEG_PAD_NS")
RESEARCH_STYLE = {k: globals()[k] for k in _STYLE_KEYS}
PAPER_STYLE = dict(
    # Round 3 (2026-09-06): the HMC head is off, digits and legend grow. [C89]
    HEADROOM=0.12,
    # BAR_H 0.50 -> 0.46 (2026-09-06, heavier residency mark). [C90]
    BAR_H=0.46,
    # Segment digits: the y tick's size. [C91]
    TS_SEG=FS_D_TICK,
    # 0.115 -> 0.126 rows = 0.095 -> 0.107 in of drawn strip on Path 1.
    STRIP_H=0.116, STRIP_GAP=0.008,   # 0.126 -> 0.116, see BAR_H
    # y tick: the family size. [C92]
    TS_Y_TICK=FS_D_TICK,
    # Legend: the family size, ceiling and floor. [C93]
    TS_LEGEND=FS_D_LEGEND,
    # Heavier residency line on a bigger band (2026-09-06). [C94]
    RES_LW=2.4, RES_CAP=0.092, RES_OFF=0.106,
    # X_MAX 1100 (round 4, measured). [C95]
    X_MAX=1100, X_TICK_MAX=1000, X_TICK_STEP=200,
    # SEG_PAD_NS 5 -> 3 ns. [C96]
    SEG_PAD_NS=3.0,
)



def _res_head():
    """How far the residency mark reaches above a bar's top edge, in rows.
    The ylim's headroom is measured from THIS, not from the bar."""
    return RES_OFF + RES_CAP


def set_style(style):
    """Switch the module between the two cuts (see the block above)."""
    global STYLE
    assert style in ("research", "paper"), style
    STYLE = style
    globals().update(RESEARCH_STYLE if style == "research" else PAPER_STYLE)
    _check_strip_stack()


def _draw_group_rule(fig, ax, bars, ys, i):
    """The dashed Path-1 / Path-3 divider and the two group names beside it. [C97]"""
    sep_y = (ys[i - 1] + ys[i]) / 2.0
    ax.axhline(sep_y, color=INK, linestyle=(0, (5, 3.5)),
               linewidth=1.1, zorder=1)
    # The two group names, one on each side of the rule. [C98]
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

    # The two names are left-aligned on their shared prefix. [C99]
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



# A duration strip is drawn through the bar's own model -> drawn map. [C100]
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
    # The frozen canvas; the combined preview grows one row per bar. [C101]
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

    # y axis: two-line tick labels, horizontal, centred per line. [C102]
    wrap = {"IntraC": "IntraC", "InterC": "InterC",
            "InterD": "InterD", "InterC/D": "InterCD"}
    ax.set_yticks(ys)
    # Second y label line = the opcode. [C103]
    ax.set_yticklabels([f"{wrap[b['name']]}\n"
                        + (OPCODE_DISPLAY.get(b['opcode'], b['opcode'])
                           if b['opcode'] not in ('R', 'W') else b['kind'])
                        for b in bars],
                       fontsize=TS_Y_TICK, color=INK, linespacing=Y_LABEL_LS,
                       ha="right", va="center", multialignment="center")
    # x limits (history in log.md). [C104]
    ax.set_xlim(0, X_MAX)
    # x tick step 200. [C105]
    ax.set_xticks(range(0, X_TICK_MAX + 1, X_TICK_STEP))
    # y floor = the strip stack plus a margin; HEADROOM on top for the legend. [C106]
    ax.set_ylim(-BAR_H / 2 - N_STRIP * (STRIP_GAP + STRIP_H) - 0.17,
                len(bars) - 1 + BAR_H / 2 + RES_HEAD + HEADROOM)
    # Axis title: not 'median latency' (device samples are batch means). [C107]
    ax.set_xlabel("Latency (ns)", fontsize=TS_AXIS, color=INK,
                  labelpad=3)
    # shared frame + grid: black box, gray dashed grid on both axes. The
    # horizontal lines land on the y ticks, i.e. on each bar's centre line.
    frame_axes(ax)
    # Design-canvas frame weights. [C108]
    for sp in ax.spines.values():
        sp.set_linewidth(1.8)
    ax.tick_params(which="both", width=1.4)
    ax.tick_params(axis="x", labelsize=TS_X_TICK)
    # pad=6 (not the 3.5 default): the two-line blocks sit 6 pt off the spine.
    ax.tick_params(axis="y", length=0, pad=6)   # bar names are the y "ticks"

    # Margins: top breathing room, right measured with ink_overflow. [C109]
    fig.subplots_adjust(left=0.115, right=0.9755,
                        top=1.0 - (title_h + 0.20) / fig_h,
                        bottom=(foot_h + 0.55) / fig_h)

    # Left margin: measured from the widest y tick label. [C110]
    LEFT_PAD_IN = 0.025
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x0_px = min(t.get_window_extent(rend).x0 for t in ax.get_yticklabels())
    fig_w_px = fig.get_figwidth() * fig.dpi
    shift = (x0_px - LEFT_PAD_IN * fig.dpi) / fig_w_px
    fig.subplots_adjust(left=0.115 - shift)

    # Bottom margin: measured, two passes. [C111]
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

    # Label-fit widening on the settled axes. [C112]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    wide = {}
    for ns in sorted({ns for b in bars
                      for _, ns in list(b["segs"]) + list(b.get("hidden", []))
                      + [("", ns) for _, _, ns in b.get("beside", [])
                         + b.get("beside_hidden", [])]}):
        number = f"{ns:.0f}"
        probe = ax.text(0, 0, number, ha="center", va="center_baseline",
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

    # One width for every label-bound segment. [C113]
    floor_ns = [ns for ns in wide if wide[ns] > ns]
    for digits in sorted({len(f"{ns:.0f}") for ns in floor_ns}):
        group = [ns for ns in floor_ns if len(f"{ns:.0f}") == digits]
        common = max(wide[ns] for ns in group)
        for ns in group:
            wide[ns] = common
        print(f"  {digits}-digit label-bound segments share {common} ns")

    for b, y in zip(bars, ys):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            # One undivided block at the measured length. [C114]
            span = max(b["meas"].values())
            ax.barh(y, span, height=BAR_H, color=UNEXPLAINED_FILL,
                    edgecolor="white", linewidth=1.2, zorder=2)
            b["_undiv_text"] = ax.text(
                span / 2.0, y, "unmodeled" if b.get("host_ntw") else UNEXPLAINED_TEXT, ha="center",
                va="center_baseline", fontsize=TS_SEG, color=INK, zorder=4)
            b["drawn"] = span
            b["end_x"] = span      # its length IS the measurement; no residual
            continue
        left = 0.0
        seg_x = [left]           # drawn x after each segment, for the fork
        for key, ns in b["segs"]:
            spec = BUCKET[key]
            # every segment draws at max(its model value, its label-fit
            # minimum) — see SEG_PAD_NS
            ns_draw = wide[ns]
            # Hatch ink: a separate unfilled rectangle for the white separator. [C115]
            hink = HATCH_INK.get(key)
            ax.barh(y, ns_draw, height=BAR_H, left=left, color=spec[1],
                    hatch=spec[2], edgecolor=hink or "white",
                    linewidth=1.2 if hink is None else 0.0, zorder=2)
            if hink is not None:
                ax.barh(y, ns_draw, height=BAR_H, left=left, color="none",
                        edgecolor="white", linewidth=1.2, zorder=3)
            used.add(key)
            if ns >= 10:                              # direct value label —
                # The digit is centred in the drawn segment (va center_baseline). [C116]
                number = f"{ns:.0f}"
                t = ax.text(left + ns_draw / 2, y, number, ha="center",
                            va="center_baseline", fontsize=TS_SEG,
                            color=spec[3], zorder=4)
                seg_labels.append((t, ns_draw, y, spec))
            left += ns_draw
            seg_x.append(left)
        b["drawn"] = left
        b["seg_x"] = seg_x
        # The residual, on every split bar. [C117]
        deltas = {k: m - b["model"] for k, m in b["meas"].items()}
        # The GDir regime is the one drawn. [C118]
        delta = deltas["GDir"]                       # + -> model too short
        x_meas = left + delta
        lo, hi = (left, x_meas) if delta >= 0 else (x_meas, left)
        # Neither residual mark is on the paper cut. [C119]
        if STYLE == "paper":
            b["drawn"] = b["end_x"] = candidate_gap(
                ax, b, y, left, delta, BAR_H, TS_SEG, RESID_INK)
        elif hi > lo:
            # Fill the residual block only when it sits past the bar. [C120]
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
        # Both regimes must lean the same way, unless inside the run's tolerance. [C121]
        same_side = (all(d >= 0 for d in deltas.values())
                     or all(d <= 0 for d in deltas.values()))
        if not same_side:
            assert all(abs(d) <= REGIME_TOL_NS for d in deltas.values()), (
                f"{label(b)}: GDir and HitMe residuals straddle zero {deltas} "
                f"by more than the run's +/-{REGIME_TOL_NS:.0f} ns regime "
                f"tolerance")
            print(f"  note: {label(b)} regimes straddle the model within "
                  f"+/-{REGIME_TOL_NS:.0f} ns: {deltas} -- GDir drawn, HitMe "
                  f"kept as a CSV column")

    # The end label: '<measured> (<measured - model>) [<TOR residency>]'. [C122]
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
            # WORD_PAD_NS: 3 x END_PAD_NS around a moved word. [C123]
            WORD_PAD_NS = 3 * END_PAD_NS
            t_und.set_ha("left")
            t_und.set_position((b["end_x"] + WORD_PAD_NS,
                                t_und.get_position()[1]))
            b["end_x"] = b["end_x"] + WORD_PAD_NS + w_ns + 2 * END_PAD_NS
        else:
            b["end_x"] = max(b["end_x"], _inv.transform((bb.x1, 0))[0])

    # No end label on the paper cut. [C124]
    if STYLE != "paper":
        for b, y in zip(bars, ys):
            meas = b["meas"]["GDir"]
            resid = ("--" if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model"))
                     else f"{meas - b['model']:+.0f}")
            t = ax.text(b["end_x"] + END_PAD_NS, y,
                        f"{meas:.0f} ({resid})\n{b.get('tor_label', tor_res_text(label(b))).strip()}",
                        ha="left", va="center_baseline", fontsize=TS_END,
                        color=INK, zorder=6)
            end_lab.append((t, y))

    # History of the read-bar residual mark. [C125]

    # The parallel strips: lookups drawn under the segment they happen in. [C126]
    _check_strip_stack()
    # Strip geometry: every strip starts at the head of the TOR segment. [C127]
    deepest = [0]                      # the deepest strip level any bar used
    # The band-limiting depth: only the stacks of the rows above count. [C128]
    deepest_above = [0]
    _perbar = {}
    for bi, (b, y) in enumerate(zip(bars, ys)):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            continue                       # undivided: no segments to hang on
        # the DRAWN span of the TOR Insertion visit on this bar (on the
        # device bars it is not the first segment), in axis ns
        lo = 0.0
        for k, ns in b["segs"]:
            if k == "tor":
                hi = lo + wide[ns]
                break
            lo += wide[ns]
        else:
            continue
        mid = (lo + hi) / 2.0
        # Each strip is (key, x, width, stack level). [C129]
        strips = [("uncore", lo, hi - mid, 0)]            # LDir: first half
        if b["strips"]:
            # Home-lookup strips only where the home looks something up. [C130]
            if b["home_lkup"]:
                # UPI always follows TOR on Path-3 bars; asserted. [C131]
                keys = [k for k, _ in b["segs"]]
                assert keys[keys.index("tor") + 1] == "upi", \
                    f"{b['name']}: UPI no longer follows TOR ({keys}) -- the " \
                    f"GDir strip's span is defined off that pair"
                # The GDir strip is half the TOR segment plus the outbound UPI leg. [C132]
                upi_w = wide[b["segs"][keys.index("tor") + 1][1]]
                strips += [("hitme", lo, hi - mid, 1),
                           ("gdir", mid, (hi - mid) + upi_w, 1)]
            s_lo = 0.0
            for k, ns in b["segs"]:
                if k == "snp":
                    s_w = wide[ns]
                    break
                s_lo += wide[ns]
            else:
                raise AssertionError(f"{b['name']}: no snp segment to hang "
                                     f"the RDir strip under")
            strips += [("rdir", s_lo, s_w / 2.0, 0)]
        # The Mem Wr strip under a WOWrInvF bar. [C133]
        for k, ns in b.get("par", []):
            assert k == "mem_wr", f"{b['name']}: unexpected parallel row {k}"
            # Legs after Snp on Path 1, with the trips split. [C134]
            x0, x1, left_, legs = None, None, 0.0, 0
            for kk, nn in b["segs"]:
                seg_lo, seg_hi = left_, left_ + wide[nn]
                left_ = seg_hi
                if kk == "snp" or kk == "gdir_upd":
                    x0 = seg_hi         # the later of the two wins (D8i)
                elif x0 is not None:
                    x1 = seg_hi
                    if kk == "link":
                        legs += 1
                        if legs == 2:       # trip 2's outbound leg: data landed
                            break
            assert x0 is not None and x1 is not None and x1 > x0, \
                f"{b['name']}: no span for the Mem Wr strip"
            strips.append(("mem_wr", x0, x1 - x0, 0))
            b.setdefault("par_span", {})[k] = f"{x1 - x0:.0f}"
        # The hidden branch as a strip, from the fork. [C135]
        leg_pos = []                   # (x, w, lvl) per hidden leg
        if b.get("hidden"):
            t = _model_at(b, b["fork_after"])
            x = b["seg_x"][b["fork_after"]]
            for i, (k, ns) in enumerate(b["hidden"]):
                t += ns
                xe = drawn_at(b, t, wide)
                strips.append((k, x, xe - x, 1))
                leg_pos.append((x, xe - x, 1))
                b.setdefault("_par_drawn", {})[("hidden", i)] = xe - x
                x = xe
        # The sub-strip over the second half of a segment. [C136]
        for fork, k, ns in b.get("under", []):
            x0, x1 = b["seg_x"][fork - 1], b["seg_x"][fork]
            strips.append((k, x0 + (x1 - x0) / 2.0, (x1 - x0) / 2.0, 0))
        # A leg beside another: beside / beside_hidden. [C137]
        def _free_level(x0, x1, lo=0):
            lvl = lo
            while any(l == lvl and x0 < sx + sw - 1e-9 and sx < x1 - 1e-9
                      for _k, sx, sw, l in strips):
                lvl += 1
            assert lvl <= 2, f"{b['name']}: a beside leg needs a fourth strip level"
            return lvl

        for i, (seq, k, ns) in enumerate(b.get("beside", [])):
            x = b["seg_x"][seq - 1]
            xe = drawn_at(b, _model_at(b, seq - 1) + ns, wide)
            strips.append((k, x, xe - x, _free_level(x, xe)))
            b.setdefault("_par_drawn", {})[("beside", i)] = xe - x
        for i, (idx, k, ns) in enumerate(b.get("beside_hidden", [])):
            px, _pw, plvl = leg_pos[idx - 1]
            pt = _model_at(b, b["fork_after"]) + sum(
                n for _, n in b["hidden"][:idx - 1])
            xe = drawn_at(b, pt + ns, wide)
            strips.append((k, px, xe - px, _free_level(px, xe, lo=plvl + 1)))
            b.setdefault("_par_drawn", {})[("beside_hidden", i)] = xe - px
        for k, x, w, lvl in strips:
            ys_ = y - BAR_H / 2 - (lvl + 1) * (STRIP_GAP + STRIP_H)
            # Hatch ink for strips, as for the in-bar segments. [C138]
            hink = HATCH_INK.get(k)
            ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                    color=BUCKET[k][1], hatch=BUCKET[k][2],
                    edgecolor=hink or "white",
                    linewidth=0.8 if hink is None else 0.0, zorder=2)
            if hink is not None:
                ax.barh(ys_, w, left=x, height=STRIP_H, align="edge",
                        color="none", edgecolor="white", linewidth=0.8,
                        zorder=3)
            used.add(k)                    # or the legend would not list it
            deepest[0] = max(deepest[0], lvl)
            next_bar = bars[bi + 1] if bi < len(bars) - 1 else None
            if next_bar is not None and (
                    next_bar.get("tor_prq_ns") is not None or
                    (label(next_bar) in TOR_RES and
                     TOR_RES[label(next_bar)][0][0] is not None)):
                # Only a row with a residency mark constrains the band. [C139]
                deepest_above[0] = max(deepest_above[0], lvl)
            if os.environ.get("LEG_DEBUG"):
                _perbar.setdefault(label(b), 0)
                _perbar[label(b)] = max(_perbar[label(b)], lvl)

    # How deep the strip stack actually went. [C140]
    N_BAND = deepest_above[0] + 1
    print(f"  strip stack: {deepest[0] + 1} level(s) used of N_STRIP {N_STRIP}; "
          f"{N_BAND} of them limit a residency band")
    if os.environ.get("LEG_DEBUG"):
        print("    per bar: " + "  ".join(f"{k}={v+1}" for k, v in _perbar.items()))
    assert deepest[0] < N_STRIP, (
        f"a bar packs {deepest[0] + 1} strip levels but N_STRIP is {N_STRIP} -- "
        f"raise N_STRIP (and re-cut BAR_H for the residency band)")

    # The TOR residency span: after the strips, before the legend. [C141]
    def _res_drawn_at(b, t_ns):
        """model time (ns from the bar's start) -> DRAWN x (axis ns). [C142]"""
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

    res_top = {}          # row y -> the highest ink this row now carries
    res_end = {}          # row y -> the span's right edge, in axis ns
    res_xy = {}           # row y -> (left, right) of the span, in axis ns
    for b, y in zip(bars, ys):
        if (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model")):
            continue                      # no TOR Insertion to anchor on
        key = label(b)
        residence = b.get("tor_prq_ns", TOR_RES[key][0][0] if key in TOR_RES else None)
        if residence is None:
            continue                      # unmeasured, or the gates withheld it
        a = _res_anchor(b)
        if a is None:
            continue
        t0, x0 = a
        x1 = _res_drawn_at(b, t0 + residence)
        yl = y + BAR_H / 2 + RES_OFF
        ax.plot([x0, x1], [yl, yl], color=RES_INK, linewidth=RES_LW,
                solid_capstyle="butt", zorder=5)
        for xc in (x0, x1):
            ax.plot([xc, xc], [yl - RES_CAP, yl + RES_CAP], color=RES_INK,
                    linewidth=RES_LW, solid_capstyle="butt", zorder=5)
        res_top[y] = yl + RES_CAP
        res_end[y] = x1
        res_xy[y] = (x0, x1)
        b["res_span"] = (x0, x1)

    # The group rule between the last Path-1 bar and the first Path-3 bar. [C143]
    boundary = [i for i in range(1, len(bars))
                if bars[i]["path"] != bars[i - 1]["path"]]
    assert len(boundary) <= 1, (
        f"expected at most one Path-1/Path-3 boundary, got {boundary}"
        " -- the dashed rule has nowhere to go")
    # A per-path render has no boundary. [C144]
    if boundary:
        _draw_group_rule(fig, ax, bars, ys, boundary[0])
    # Geometry report: bar and strip thickness are results; print them. [C145]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    y_lo, y_hi = ax.get_ylim()
    row_in = ax.get_window_extent(rend).height / (y_hi - y_lo) / fig.dpi
    floor = -BAR_H / 2 - N_STRIP * (STRIP_GAP + STRIP_H)
    band_floor = -BAR_H / 2 - N_BAND * (STRIP_GAP + STRIP_H)
    print(f"  geometry: row {row_in:.3f} in, bar {BAR_H * row_in:.3f} in, "
          f"strip {STRIP_H * row_in:.3f} in, gap {STRIP_GAP * row_in:.3f} in, "
          f"strips end {floor:+.3f} rows -> "
          f"{(floor - y_lo) * row_in:+.3f} in above the axis floor")
    # The residency band, reported. [C146]
    band = (1 + band_floor) - BAR_H / 2
    below = RES_OFF - RES_CAP
    above = band - (RES_OFF + RES_CAP)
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
                        for b, yy in zip(bars, ys) if "res_span" in b))

    def leg_label(k):
        # the footnote star exists only on the annotated render; the paper
        # caption carries the method text for the clean one
        star = "*" if (annotated and k == "link") else ""
        return BUCKET[k][0] + star

    # edgecolor white on every patch, hatched or not. [C147]
    top_keys = [k for k in LEGEND_TOP if k in used]
    bot_keys = [k for k in LEGEND_BOT if k in used]
    # One swatch per label. [C148]
    _seen = set()

    def _one_per_label(ks):
        out = []
        for k in ks:
            if BUCKET[k][0] in _seen:
                continue
            _seen.add(BUCKET[k][0])
            out.append(k)
        return out

    top_keys, bot_keys = _one_per_label(top_keys), _one_per_label(bot_keys)
    _missing = ({BUCKET[k][0] for k in used}
                - {BUCKET[k][0] for k in top_keys + bot_keys})
    assert not _missing, f"drawn buckets missing from the legend: {sorted(_missing)}"

    def mk(k):
        return Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                     edgecolor=HATCH_INK.get(k, "white"), label=leg_label(k))

    # One legend artist that picks its own shape. [C149]
    def mk(k):
        return Patch(facecolor=BUCKET[k][1], hatch=BUCKET[k][2],
                     edgecolor=HATCH_INK.get(k, "white"), label=leg_label(k))

    keys = top_keys + bot_keys
    _HS = lambda kk: [mk(k) for k in kk]
    # The legend picks its own size and shape. [C150]
    LEG_NCOL = (2, 3, 4, 5, 6)
    # LEG_MIN_GAP_IN 0.10 -> 0.03 in. [C151]
    LEG_MIN_GAP_IN = 0.03
    # The split shape is a grid of corner block sizes. [C152]
    LEG_SPLIT_TOP = [(nc, nc * rows) for nc in (2, 3) for rows in (2, 3, 4, 5)]
    # Legend packing tightened (2026-09-06). [C153]
    _LEGKW = dict(loc="upper right", handlelength=0.40, handleheight=0.80,
                  labelspacing=0.05, columnspacing=0.16, handletextpad=0.12,
                  borderpad=0.04, **dict(LEGEND_KW, borderaxespad=0.0))

    def _min_gap(arts):
        """Smallest daylight between ANY block and ANY row, design-canvas
        inches; a row is clear when it clears every block."""
        fig.canvas.draw()
        r = fig.canvas.get_renderer()
        boxes = [a.get_frame().get_window_extent(r) for a in arts]
        # A block that leaves the plot box is not a candidate. [C154]
        axb = ax.get_window_extent(r)
        out = max(max(axb.x0 - bx.x0, bx.x1 - axb.x1,
                      axb.y0 - bx.y0, bx.y1 - axb.y1) for bx in boxes)
        if out > 0.5:
            return -out / fig.dpi
        # A row ends at its end label. [C155]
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
        return [ax.legend(handles=[mk(k) for k in keys], ncol=nc, **dict(_LEGKW, fontsize=fs))]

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
        fs = TS_LEGEND                      # the size is FIXED; see the block above
        one = max(((_try(lambda: _one(fs, nc)), nc) for nc in LEG_NCOL),
                  key=lambda t: t[0])
        best = None
        for nc, n_top in LEG_SPLIT_TOP:
            g = _try(lambda: _split(fs, nc, n_top))
            if g is not None and (best is None or g > best[0]):
                best = (g, nc, n_top)
        if os.environ.get("LEG_DEBUG"):
            print(f"    [{fs:.0f} pt] one: " +
                  " ".join(f"n{nc}={_try(lambda: _one(fs, nc)):+.3f}"
                           for nc in LEG_NCOL) +
                  "  split: " +
                  " ".join(f"{nc}x{n}={(_try(lambda: _split(fs, nc, n)) or float('nan')):+.3f}"
                           for nc, n in LEG_SPLIT_TOP))
        # ONE BLOCK WINS ANY TIE: the split only exists to buy room, so a
        # panel that does not need it does not get it.
        if one[0] >= LEG_MIN_GAP_IN:
            return fs, ("one", one[1]), one[0]
        if best is not None and best[0] >= LEG_MIN_GAP_IN:
            return fs, ("split", best[1], best[2]), best[0]
        # Nothing clears at the one size: take the roomiest shape. [C156]
        if best is not None and best[0] > one[0]:
            return fs, ("split", best[1], best[2]), best[0]
        return fs, ("one", one[1]), one[0]

    _fs, _shape, _gap = _pick_legend()
    print(f"  legend: {_fs:.0f} pt (fixed, PLOT_STYLE.md s2), "
          f"{f'{_shape[1]}-col corner of {_shape[2]} + 1 column under it' if _shape[0] == 'split' else f'one block, ncol {_shape[1]}'}"
          f", {_gap:+.3f} in of design-canvas daylight from the nearest row")
    if _shape[0] == "split":
        _arts = _split(_fs, _shape[1], _shape[2])
        # One L-shaped outline around both blocks. [C157]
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
        leg = ax.legend(handles=[mk(k) for k in keys], ncol=_shape[1],
                        **dict(_LEGKW, fontsize=_fs))
        leg.get_frame().set_linewidth(1.2)
        leg.set_zorder(10)
        leg_arts = [leg]

    # A label wider than its segment is lifted above the bar. [C158]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    x_lo, x_hi = ax.get_xlim()
    px_per_ns = ax.get_window_extent(rend).width / (x_hi - x_lo)
    # The measured-tick dodge. [C159]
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
        # A leg whose number is already on its bar drops its label. [C160]
        if sum(1 for tt, _, yy, _ in seg_labels
               if yy == y and tt.get_text() == t.get_text()) > 1:
            t.set_text("")
            continue
        # The paper cut deletes such a label instead of lifting it. [C161]
        if STYLE == "paper":
            dropped_labels.append((label_of_row[y], t.get_text()))
            t.set_text("")
            continue
        cx = min(max(t.get_position()[0], x_lo + w_ns / 2), x_hi - w_ns / 2)
        # va baseline; a lifted label clears the residency line. [C162]
        span = res_xy.get(y)
        over = (span is not None
                and cx - w_ns / 2 < span[1] and span[0] < cx + w_ns / 2)
        t.set_position((cx, y + BAR_H / 2
                        + (RES_OFF + RES_CAP + 0.03 if over else 0.03)))
        t.set_va("baseline")
        t.set_color(spec[1])          # the fill color: white would vanish here

    if dropped_labels:
        print("  paper cut, value labels DELETED (too wide for their own "
              "segment; the legend still names the bucket):")
        for nm, txt in dropped_labels:
            print(f"    {nm:<21} {txt}")

    # Fit report for the legend against the bars. [C163]
    fig.canvas.draw()
    rend = fig.canvas.get_renderer()
    lbs = [a.get_frame().get_window_extent(rend) for a in leg_arts]
    # The row ends at the end label. [C164]
    x_lo_, x_hi_ = ax.get_xlim()
    px_per_ns_ = ax.get_window_extent(rend).width / (x_hi_ - x_lo_)
    lab_r = {y: t.get_window_extent(rend).x1 for t, y in end_lab}
    rightmost = (max((px - ax.get_window_extent(rend).x0) / px_per_ns_ + x_lo_
                     for px in lab_r.values()) if lab_r else None)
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
        # A row is clear when it clears every legend block. [C165]
        per = [(max((lb.x0 - end_px) / fig.dpi, (lb.y0 - (yb + half)) / fig.dpi),
                "horizontal" if (lb.x0 - end_px) >= (lb.y0 - (yb + half))
                else "vertical") for lb in lbs]
        gap_in, axis = min(per, key=lambda t: t[0])
        ok = ok and gap_in > 0
        print(f"  legend vs {label(b):<21} {gap_in:+.3f} in {axis} daylight on "
              f"the design canvas ({gap_in / 2:+.3f} in printed) -> "
              f"{'FITS' if gap_in > 0 else 'OVERLAPS'}")
    if not ok:
        print("  ^^ legend OVERLAPS a bar -- fix it with legend packing / "
              "ncol / the x limit / BAR_H, or by cutting an entry; NOT with "
              "TS_LEGEND, which is the one family size since 2026-09-08, and "
              "never by moving the canvas (PLOT_STYLE.md s1b, s2)")

    # Fit report for the two-line y tick labels. [C166]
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
        # gap_in converts to em with 72 / TS_Y_TICK. [C167]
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
                         "Read-latency breakdown, dirty holder — four topologies",
                         fontsize=TS_TITLE, color=INK, fontweight="semibold",
                         ha="left", va="top")
        foot = fig.text(0.03, 0.012,
                 "* CXL Cross 168 = (S1.S1_S.CXL_R-nc 310) − (HMC Lkup 120) − (TOR Insertion 22), run-internal;\n"
                 "  canon event-14 220 folds in an E-holder on-die snoop + this terminal visit.\n"
                 "  HMC Lkup 120 = the device self-hit endpoint; HMC Fill 127 = shared − nc, the install;\n"
                 "  UPI = canon 64; Snp 38 = canon event-21 T_edwn, on all four bars.\n"
                 "  The core pipeline stall (22) and the L1/L2 lookup (3) are excluded from the bar AND from\n"
                 "  the total: 89→64, 477→474, 151→126, 617→614 (not drawn).\n"
                 "  Every CHA visit does the snoop-filter and the LLC-data lookup in ONE pass (canon 22 ns), drawn\n"
                 "  as the LDir Lkup strip under the segment. The strip has no duration of its own; never quote\n"
                 "  LDir Lkup as 22 ns -- 22 is the whole visit.  GDir / HitMe / RDir are strips too.\n"
                 "  STATISTIC: the host bars are the median of per-op TSC samples; the device bars are per-BATCH\n"
                 "  MEANS — the generator times 64 lines as one task and reports cycles/64.\n"
                 "  Runs: results/cacheline_state_lat_20260615_new_s_construction (Path 1),\n"
                 "        log/fwd_hitme_breakdown/20260828_0630 (Path 3)",
                 fontsize=TS_FOOT, color=INK2, va="bottom")

        # TS_TITLE and TS_FOOT are ceilings. [C168]
        fig.canvas.draw()
        rend = fig.canvas.get_renderer()
        for artist, box_h in ((title, title_h), (foot, foot_h)):
            bb = artist.get_window_extent(rend)
            avail_w = FIG_W - bb.x0 / fig.dpi - 0.06
            k = min(avail_w / (bb.width / fig.dpi),
                    (box_h - 0.04) / (bb.height / fig.dpi), 1.0)
            if k < 1.0:
                artist.set_fontsize(artist.get_fontsize() * k)

    # Canvas width frozen; height is the float's (paper) or grows (combined). [C169]
    if not annotated:
        # The width is frozen on every render. [C170]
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

    # No label may leave the canvas. [C171]
    over = ink_overflow(fig)
    print(f"  ink_overflow: {len(over)} item(s)"
          + ("" if not over else f" -- {over}"))
    assert not over, f"text ink leaves the canvas: {over}"

    fig.savefig(out_path, dpi=300)
    plt.close(fig)
    print(f"wrote {out_path}")
    return wide


def write_data_csv(bars, wide):
    os.makedirs(HERE / "data", exist_ok=True)
    p = HERE / "data" / "path1_segments.csv"
    with open(p, "w", newline="") as fh:
        w = csv.writer(fh, lineterminator="\n")
        # The CSV's measured_* columns. [C172]
        w.writerow(["bar", "path", "corner", "frame", "source_run", "bucket",
                    "ns", "drawn_ns", "parallel", "model_total",
                    "measured_gdir", "residual_gdir",
                    "measured_hitme", "residual_hitme", "dropped_ns",
                    "measured_full_gdir", "measured_full_hitme",
                    "tor_res_ns", "tor_res_req_ns", "tor_res_home_ns",
                    "tor_res_at", "tor_res_run"])
        for b in bars:
            # An undivided bar draws no segment: drawn_ns stays empty. [C173]
            undivided = (b["opcode"] in UNEXPLAINED_OPCODES or b.get("no_model"))
            # wide.get: a partial render leaves the other half's columns empty. [C174]
            rows = [(k, ns,
                     ("" if undivided or ns not in wide
                      else f"{wide[ns]:.0f}"), 0)
                    for k, ns in b["segs"]]
            if b.get("no_model"):
                rows = [("unmodeled", b["meas"]["GDir"],
                         f"{b['meas']['GDir']:.0f}", 0)]
            # The hidden branch rows (parallel = 2). [C175]
            _pd = b.get("_par_drawn", {})
            rows += [(k, ns, ("" if ns not in wide else
                              f"{_pd.get(('hidden', i), wide[ns]):.0f}"), 2)
                     for i, (k, ns) in enumerate(b.get("hidden", []))]
            # parallel = 3: a SUB-STRIP, a span over the second half of a
            # segment (drawn_ns = that half-width), never summed.
            rows += [(k, ns, ("" if undivided else
                              f"{(b['seg_x'][f] - b['seg_x'][f - 1]) / 2.0:.0f}"), 3)
                     for f, k, ns in b.get("under", [])]
            # parallel = 4: a beside leg. [C176]
            rows += ([(k, ns, ("" if ns not in wide else
                               f"{_pd.get(('beside', i), wide[ns]):.0f}"), 4)
                      for i, (_, k, ns) in enumerate(b.get("beside", []))]
                     + [(k, ns, ("" if ns not in wide else
                                 f"{_pd.get(('beside_hidden', i), wide[ns]):.0f}"), 4)
                        for i, (_, k, ns) in enumerate(b.get("beside_hidden", []))])
            # Strip rows (parallel = 1). [C177]
            def half(*keys):
                if undivided or any(k not in wide for k in keys):
                    return ""
                return f"{sum(wide[k] for k in keys) / 2.0:.0f}"
            tor = dict(b["segs"]).get("tor")
            if tor is not None:
                rows += [("uncore", tor, half(tor), 1)]
            if b["strips"]:
                upi = dict(b["segs"])["upi"]
                snp = dict(b["segs"])["snp"]
                # Home-lookup rows only where the home looks something up. [C178]
                if b["home_lkup"]:
                    rows += [("hitme", tor, half(tor), 1),
                             # gdir: half of TOR plus the outbound UPI leg. [C179]
                             ("gdir", b.get("gdir_ns", GDIR_STRIP_NS),
                              "" if (tor not in wide or upi not in wide)
                              else f"{wide[tor] / 2.0 + wide[upi]:.0f}", 1)]
                # rdir shadows the Snp bundle it rides in. [C180]
                rows += [("rdir", snp, half(snp), 1)]
            # The Mem Wr strip row under a WOWrInvF bar. [C181]
            for k, ns in b.get("par", []):
                rows += [(k, ns, b.get("par_span", {}).get(k, ""), 1)]
            exact = b.get("event_reconstruction", False)
            num = lambda x: f"{x:g}" if exact else f"{x:.0f}"
            tor_text = tor_res_text(label(b)).strip(" []")
            tor_cols = _tor_res_cols(label(b))
            tor_at = TOR_RES[label(b)][1] if label(b) in TOR_RES else ""
            tor_run = TOR_RES_RUNS.get(label(b), TOR_RES_RUN) if label(b) in TOR_RES else ""
            if exact:
                r = b["source_record"]
                tor_text = f"{r['prq_mean_ns']:.0f}†"
                tor_cols = (f"{r['prq_mean_ns']:.3f}", "")
                tor_at = "independent lo63 fenced PRQ; schematic anchor at first TOR midpoint"
                tor_run = "log/llc_breakdown_counters/20260911_h63/H63"
            for key, ns, drawn, par in rows:
                w.writerow([label(b), b["path"], b["corner"], b["frame"],
                            # a hypothesis bar's MEASURED total is still the
                            # June sweep's; a hidden branch has none
                            b.get("source_run", SOURCE_RUN.get(label(b), "")), key,
                            num(ns), drawn, par,
                            "" if b.get("no_model") else num(b['model']),
                            f"{b['meas']['GDir']:.0f}",
                            ("" if b.get("no_model") else f"{b['resid']['GDir']:+g}" if exact
                             else f"{b['resid']['GDir']:+.0f}"),
                            f"{b['meas']['HitMe']:.0f}"
                            if "HitMe" in b["meas"] else "",
                            f"{b['resid']['HitMe']:+.0f}"
                            if "HitMe" in b["resid"] else "",
                            f"{b['dropped_ns']:.0f}",
                            f"{b['meas_full']['GDir']:.0f}",
                            f"{b['meas_full']['HitMe']:.0f}"
                            if "HitMe" in b["meas_full"] else "",
                            tor_text, *tor_cols, tor_at, tor_run])
    print(f"wrote {p}")


def main():
    # Inter Medium everywhere, with an explicit fallback. [C182]
    plt.rcParams["font.family"] = ["Inter", "DejaVu Sans"]
    plt.rcParams["font.weight"] = "medium"
    plt.rcParams["axes.labelweight"] = "medium"
    plt.rcParams["axes.titleweight"] = "medium"
    # USENIX rejects Type 3; 42 embeds the TrueType outlines instead
    plt.rcParams["pdf.fonttype"] = 42
    plt.rcParams["ps.fonttype"] = 42

    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--path", default="all", choices=["all", "both", "1", "3"],
                    help="'all' (default) renders the combined figure AND the "
                         "two per-path ones; 'both' only the combined; '1' / "
                         "'3' only that half")
    # The two cuts: `paper` ships, `research` writes _research files. [C183]
    ap.add_argument("--style", default="both",
                    choices=["both", "research", "paper"],
                    help="'both' (default) renders each per-path figure twice: "
                         "the paper cut as breakdown_resid_p<N>.pdf and the "
                         "working cut as breakdown_resid_p<N>_research.pdf")
    a = ap.parse_args()
    want = {"all": [(1, 3), (1,), (3,)], "both": [(1, 3)],
            "1": [(1,)], "3": [(3,)]}[a.path]
    styles = ["research", "paper"] if a.style == "both" else [a.style]

    # drawn = the rendered bar length, same in both cuts. [C184]
    wide, wide_csv, combined = None, None, None
    for style in styles:
        set_style(style)
        for paths in want:
            # The combined sheet is a working preview, research cut only. [C185]
            if style == "paper" and len(paths) == 2:
                continue
            bars = all_bars(paths)
            stem = ("breakdown_resid_p13" if len(paths) == 2
                    else f"breakdown_resid_p{paths[0]}"
                         + ("_research" if style == "research" else ""))
            print(f"\n=== {stem}  [{style} cut]: {len(bars)} bars ===")
            # PNG + PDF only. [C186]
            for ext in ("png", "pdf"):
                wide = draw(bars, HERE / f"{stem}.{ext}", annotated=False,
                            combined=len(paths) == 2)
            if style == "research" and len(paths) == 2:
                # The frozen CSV is the research cut's. [C187]
                combined, wide_csv = bars, wide

    # The CSV and the audit table always cover all eight bars. [C188]
    if combined is None:
        print("\n(no combined research render in this run -- "
              "data/path1_segments.csv left as it was)")
        return
    print(f"\ndropped from every bar: {' + '.join(DROPPED)}")
    # The bookkeeping table. [C189]
    print(f"{'bar':<21}{'path':>5}{'full':>6}{'drop':>6}{'meas':>6}"
          f"{'model':>7}{'resid':>7}{'drawn':>7}{'meas@H':>8}{'res@H':>7}  "
          f"source of measured")
    for b in combined:
        h = (f"{b['meas']['HitMe']:>8.0f}{b['resid']['HitMe']:>+7.0f}"
             if "HitMe" in b["meas"] else f"{'-':>8}{'-':>7}")
        src = b.get("source_run", SOURCE_RUN.get(label(b), "")) + (" (model: author's hypothesis 2026-09-04)"
                                      if b.get("hyp") else "")
        if b.get("no_model"):
            print(f"{label(b):<21} path={b['path']} measured={b['meas']['GDir']:.0f} "
                  f"model=-- residual=-- TOR=--  {src}")
            continue
        print(f"{label(b):<21}{b['path']:>5}{b['meas_full']['GDir']:>6.0f}"
              f"{b['dropped_ns']:>6.0f}{b['meas']['GDir']:>6.0f}"
              f"{b['model']:>7.0f}{b['resid']['GDir']:>+7.0f}"
              f"{b['drawn']:>7.0f}{h}  {src}")
    # per-segment account for the four write bars, the one thing the read bars
    # already have a settled table for and the write bars do not
    print("\nwrite bars, segment by segment.  `unexplained` = measured - "
          "model, the block drawn unnamed and hatched at the end of the bar\n"
          "(Dev Data Push 56 is IN the model on the device bars since "
          "2026-09-02; InterD ItoMWr is its anchor, so its 0 is by\n"
          "construction);\n"
          "the CSV's residual_gdir column keeps the figure's long-standing "
          "sign, model - measured, so the two differ only in sign:")
    for b in combined:
        if b["kind"] != "W":
            continue
        if b.get("no_model"):
            print(f"  {label(b):<21} unmodeled measurement; no residual or TOR")
            continue
        segs = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in b["segs"])
        par = "  ".join(f"[{BUCKET[k][0]} {ns:.0f} strip]"
                        for k, ns in b.get("par", []))
        print(f"  {label(b):<21} {segs}  {par}")
        if b.get("hidden"):
            hid = "  ".join(f"{BUCKET[k][0]} {ns:.0f}" for k, ns in b["hidden"])
            print(f"  {'':<12} hidden branch, a strip from the end of segment "
                  f"{b['fork_after']}: {hid} = "
                  f"{sum(ns for _, ns in b['hidden']):.0f} ns, in parallel; "
                  f"not summed, not measured")
        for f, k, ns in b.get("beside", []):
            print(f"  {'':<12} beside: {BUCKET[k][0]} {ns:.0f} beside segment {f} "
                  f"({BUCKET[b['segs'][f - 1][0]][0]} {b['segs'][f - 1][1]:.0f}); "
                  f"in parallel, not in the model total")
        for f, k, ns in b.get("beside_hidden", []):
            hk, hns = b["hidden"][f - 1]
            print(f"  {'':<12} beside: {BUCKET[k][0]} {ns:.0f} beside hidden leg {f} "
                  f"({BUCKET[hk][0]} {hns:.0f}); in parallel, not in the model total")
        for f, k, ns in b.get("under", []):
            print(f"  {'':<12} sub-strip: {BUCKET[k][0]} {ns:.0f} over the second "
                  f"half of segment {f} ({BUCKET[b['segs'][f - 1][0]][0]} "
                  f"{b['segs'][f - 1][1]:.0f}); not summed")
        print(f"  {'':<12} model {b['model']:.0f}  measured "
              f"{b['meas']['GDir']:.0f}  unexplained "
              f"{b['meas']['GDir'] - b['model']:+.0f}  "
              f"({b['meas_full']['GDir']:.0f} full - {b['dropped_ns']:.0f})")
    write_data_csv(combined, wide_csv)


if __name__ == "__main__":
    main()
