#!/usr/bin/env python3
"""extract_path2_data - freeze the numbers behind the path2 bandwidth-saturation figure.

File:        doc/writing/plots/path2/saturation/extract_path2_data.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Figure 2 has two arms that come from two different sweeps.  This script
    reads both source CSVs under log/, reduces them, and writes two small
    frozen CSVs into data/ so the plotting step never touches log/ again.
    (Repo rule: log/ is the raw-run area and the user hand-picks from it; a
    paper figure must not silently re-derive itself when a log is re-merged.)

    ARM A - host is the requester.  log/bw_hdm_coldsat_v1/merged/bw.csv.
        A thread ladder at a FIXED 512 MiB working set, run with
        bw_run --cold-pass: each point is one round of (CLFLUSHOPT the whole
        window, barrier, walk it exactly once), timing only the walk.  Every
        measured byte therefore comes from memory at every thread count, which
        is what makes this a memory-rate curve instead of a residency curve.
        3 reps per cell -> median plus the min/max envelope.

    ARM B - device is the requester.  log/bw_srcurve_all.csv.
        The device has no offered-load knob (see README/log.md), so each
        (path, hint) is a single sustained ceiling, not a curve.  We take the
        median over every open-loop cell at working set >= 8 MiB, which is
        deep past the 256 KiB DCOH capacity cliff, so no cell is served from
        the device cache.  The iMC CAS witness is carried alongside because a
        bare device GiB/s is under-determined (DCOH hit vs miss differ ~3.1x).

Usage:
    python3 doc/writing/plots/path2/saturation/extract_path2_data.py
        [--repo-root DIR] [--out-dir DIR]
"""
from __future__ import annotations

import argparse
import csv
import glob
import json
import os
import re
import statistics
import subprocess
import sys

MiB = 1024 * 1024

# --- ARM A -----------------------------------------------------------------

HOST_CSV = "log/bw_hdm_coldsat_v1/merged/bw.csv"

# case name -> HDM.coldsat.<op_socket>.<target>.<dir>.t<threads>
HOST_CASE_RE = re.compile(r"^HDM\.coldsat\.(s[01])\.(\w+)\.(rd|wr|wrnt)\.t(\d+)$")

# The four curves, in the fixed order they are drawn and coloured.  Display
# names follow the topology vocabulary of doc/opened_issues/perf_plot_drawing.md
# (Figure 1's corner table): "inter-" means the request leaves the requesting
# socket.  key = (op_socket, target).
HOST_ARMS = [
    ("s1", "dram_s1", "intra-socket",       "LS core -> LS DRAM"),
    ("s1", "dram_s0", "inter-socket",       "LS core -> RS DRAM (crosses UPI)"),
    ("s1", "hdm",     "host->HDM local",    "LS core -> HDM (crosses CXL)"),
    ("s0", "hdm",     "host->HDM remote",   "RS core -> HDM (crosses UPI + CXL)"),
]

HOST_DIR = "rd"

# 32 threads is EXCLUDED, not missing.  The run's own analysis.txt records
# "LOWER BOUND at threads 32: the spin-waiting conductor had no free physical
# core and shared one with a worker" for every arm.  Plotting it would draw a
# fake decline caused by the harness, not by the memory path.
HOST_THREADS_KEEP = [1, 2, 4, 8, 16, 24]
HOST_THREADS_EXCLUDED = {32: "conductor thread shared a physical core with a worker (run analysis.txt)"}

# --- ARM B -----------------------------------------------------------------

DEV_CSV = "log/bw_srcurve_all.csv"

# THE DUAL-PORT SOURCE, and why it is a separate glob rather than another row
# in DEV_CSV.  The 2026-08-13 rerun is a different harness path (`bw_run
# --ports`, driven by python/experiments/dualport_rerun/dualport_sweep.py), so
# its rows carry a different `case` vocabulary and a `corner=`/`ports=` pair in
# notes instead of a `row=`.  Reading it through its own selector keeps this
# extractor honest about which campaign each level came from — the alternative,
# merging the CSVs by hand, is what left the frozen data and this file
# disagreeing in the first place.
#
# Every device level appears at BOTH port counts.  Which of them the FIGURE
# draws is the plot script's decision (DEV_DRAW_DUAL), not this one's: the data
# file carries all twelve so the choice stays auditable and reversible.
DEV_DUAL_GLOB = "log/dualport_rerun/*/dualport.csv"
# 2026-09-01: the two host-DRAM levels at TWO ports are re-measured by the
# device_bw_ceiling campaign (1 GiB window, 2 ports, unpaced, 3 reps, with the
# host CXL-port flit counters alongside so the LINK's utilisation is known at
# the level).  Those rows REPLACE the 2026-08-13 dual-port rows for
# (LS DRAM | RS DRAM) x (nc | shared); the HDM rows keep the 2026-08-13 source,
# which that campaign did not cover.  Results doc:
# doc/opened_issues/device_bw_ceiling/README.md.
DEV_CEIL_RUN = "log/device_bw_ceiling/20260901_2147"
DEV_CEIL_ROWS = {"s1dram": "LS DRAM", "s0dram": "RS DRAM"}
DEV_CEIL_OPS = {"rd_nc": "nc", "rd_shared": "shared"}

# corner id -> (display path, hint).  The corners come from the rerun's phase
# tables: E1 is the non-allocating read, E2 the allocating one, E6 the HDM row
# (whose host-DRAM controls ran in the same window and are E6.ctl_dram.*).
DEV_DUAL_CORNERS = {
    "E1.nc.dram_s1":     ("LS DRAM", "nc"),
    "E2.shared.dram_1":  ("LS DRAM", "shared"),
    "E1.nc.dram_s0":     ("RS DRAM", "nc"),
    "E2.shared.dram_0":  ("RS DRAM", "shared"),
    "E6.hdm.nc":         ("HDM",     "nc"),
    "E6.hdm.shared":     ("HDM",     "shared"),
}

DEV_MIN_WS = 8 * MiB          # >> the 256 KiB DCOH capacity cliff
DEV_MIN_DUTY = 0.99           # below this the generator was drain-limited

# (topology filter, hint, display path, display hint, witness semantics)
#
# The two host-DRAM sockets are kept SEPARATE, not merged.  They were folded
# together in the first cut because they agree to <=0.82%, but
# "the device pays nothing to cross UPI while the host pays 2.2x" is a result
# in its own right, and a merged row cannot state it.  The device sits on
# socket 1, so dram_s1 is its LOCAL socket (LS) and dram_s0 is REMOTE (RS).
DEV_ARMS = [
    (("dev->dram_s1",), "nc",     "LS DRAM", "nc (RdCurr)",       "imc"),
    (("dev->dram_s1",), "shared", "LS DRAM", "shared (RdShared)", "imc"),
    (("dev->dram_s0",), "nc",     "RS DRAM", "nc (RdCurr)",       "imc"),
    (("dev->dram_s0",), "shared", "RS DRAM", "shared (RdShared)", "imc"),
    (("dev->hdm",),     "nc",     "HDM",     "nc (RdCurr)",       "none"),
    (("dev->hdm",),     "shared", "HDM",     "shared (RdShared)", "none"),
]

# Source-state rows whose iMC CAS witness is a valid "came from DRAM" test.
# The cache-resident source rows (l2/llc/hmc) read low CAS BY CONSTRUCTION -
# that is the setup working, not a device-cache hit - so they must not be
# averaged into the witness.
DEV_WITNESS_ROWS = {"s0_dram", "s1_dram"}


def notes_field(notes: str, key: str) -> str:
    m = re.search(r"(?:^|;)" + re.escape(key) + r"=([^;]*)", notes or "")
    return m.group(1) if m else ""


def fnum(s):
    try:
        return float(s)
    except (TypeError, ValueError):
        return None


def git_sha(root: str) -> str:
    try:
        return subprocess.run(["git", "-C", root, "rev-parse", "HEAD"],
                              capture_output=True, text=True, check=True).stdout.strip()
    except Exception:
        return "unknown"


def load_rows(path: str):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


# ---------------------------------------------------------------------------
# ARM A
# ---------------------------------------------------------------------------

def build_host(root: str):
    rows = load_rows(os.path.join(root, HOST_CSV))
    # (socket, target, threads) -> list of GiB/s, and the matching Mops/s
    bucket: dict[tuple, list[float]] = {}
    mbucket: dict[tuple, list[float]] = {}
    duty: dict[tuple, list[float]] = {}
    for r in rows:
        m = HOST_CASE_RE.match(r["case"])
        if not m:
            continue
        sock, target, dirn, threads = m.group(1), m.group(2), m.group(3), int(m.group(4))
        if dirn != HOST_DIR:
            continue
        g, mo = fnum(r["equiv_gibs"]), fnum(r["complete_mops"])
        if g is None or mo is None:
            continue
        k = (sock, target, threads)
        bucket.setdefault(k, []).append(g)
        mbucket.setdefault(k, []).append(mo)
        d = fnum(notes_field(r["notes"], "duty"))
        if d is not None:
            duty.setdefault(k, []).append(d)

    out = []
    for sock, target, label, detail in HOST_ARMS:
        for t in HOST_THREADS_KEEP:
            v = bucket.get((sock, target, t))
            mv = mbucket.get((sock, target, t))
            if not v or not mv:
                raise SystemExit("missing host cell: %s %s t%d" % (sock, target, t))
            out.append({
                "arm": label,
                "detail": detail,
                "op_socket": sock,
                "target": target,
                "dir": HOST_DIR,
                "threads": t,
                "reps": len(v),
                # Mops/s is the axis the figure plots; GiB/s is the SAME
                # quantity x 64 B, kept so the second tick row can be checked.
                "mops_median": round(statistics.median(mv), 3),
                "mops_min": round(min(mv), 3),
                "mops_max": round(max(mv), 3),
                "gibs_median": round(statistics.median(v), 4),
                "gibs_min": round(min(v), 4),
                "gibs_max": round(max(v), 4),
                "duty_min": round(min(duty.get((sock, target, t), [float("nan")])), 4),
            })
    return out


# ---------------------------------------------------------------------------
# ARM B
# ---------------------------------------------------------------------------

def build_device(root: str):
    rows = load_rows(os.path.join(root, DEV_CSV))
    out = []
    for topos, hint, path_label, hint_label, witness_kind in DEV_ARMS:
        mops, gibs, wit, srcrows = [], [], [], set()
        for r in rows:
            if r["topology"] not in topos or r["hint"] != hint:
                continue
            ws = int(r["working_set_bytes"] or 0)
            if ws < DEV_MIN_WS:
                continue
            d = fnum(notes_field(r["notes"], "duty"))
            if d is None or d < DEV_MIN_DUTY:
                continue
            mo, gi = fnum(r["complete_mops"]), fnum(r["equiv_gibs"])
            if mo is None or gi is None:
                continue
            mops.append(mo)
            gibs.append(gi)
            srow = notes_field(r["notes"], "row")
            srcrows.add(srow)
            if witness_kind == "imc" and srow in DEV_WITNESS_ROWS:
                c = fnum(notes_field(r["notes"], "imc_cas_rd_per_op"))
                if c is not None:
                    wit.append(c)
        if not mops:
            raise SystemExit("missing device cells: %s %s" % (topos, hint))
        rec = {
            "path": path_label,
            "hint": hint,
            "hint_label": hint_label,
            # ONE request port.  Named explicitly on every row rather than
            # left implicit, because the plot keys device levels by
            # (path, hint, ports) — and before that key existed, a dual-port
            # row with the same path+hint silently OVERWROTE its single-port
            # twin: no error, no missing rule, just a level that quietly meant
            # something else.
            "ports": 1,
            "cells": len(mops),
            "source_rows": "|".join(sorted(srcrows)),
            "mops_median": round(statistics.median(mops), 3),
            "mops_min": round(min(mops), 3),
            "mops_max": round(max(mops), 3),
            "gibs_median": round(statistics.median(gibs), 4),
            "gibs_min": round(min(gibs), 4),
            "gibs_max": round(max(gibs), 4),
        }
        if witness_kind == "imc" and wit:
            rec["witness"] = "imc_cas_rd_per_op"
            rec["witness_min"] = round(min(wit), 4)
            rec["witness_max"] = round(max(wit), 4)
            rec["witness_note"] = ("cold-DRAM source rows only (%s); cache-resident source "
                                   "rows read low BY CONSTRUCTION" % ",".join(sorted(DEV_WITNESS_ROWS)))
        else:
            rec["witness"] = "none"
            rec["witness_min"] = ""
            rec["witness_max"] = ""
            rec["witness_note"] = ("HDM media is not on the host iMC, so imc_cas carries no "
                                   "information here; the miss proof for this row is the "
                                   "ratio-to-control instrument")
        out.append(rec)
    out.extend(build_device_dual(root))
    return out


def build_device_dual(root: str):
    """The same six levels at TWO request ports, from the 2026-08-13 rerun.

    One TGEN port saturates a one-request-per-PLD-cycle AXI interface at ~398
    Mops/s, so every single-port level above is the GENERATOR's ceiling rather
    than the device's, and the port count is the only knob that can see past
    it.  Exactly one of the six moves: `nc` on host DRAM goes x1.98.  The other
    five are flat to 0.3 %, which is what makes them device properties.

    Same gates as the single-port pass — working set >= 8 MiB (far past the
    256 KiB DCOH capacity cliff) and duty >= 0.99 — so the two are comparable
    cell for cell rather than merely adjacent in one file.
    """
    paths = sorted(glob.glob(os.path.join(root, DEV_DUAL_GLOB)))
    if not paths:
        print("[warn] no dual-port runs under %s — device_ceiling.csv will "
              "carry single-port rows only" % DEV_DUAL_GLOB)
        return []

    acc: dict[tuple, dict] = {}
    for p in paths:
        for r in load_rows(p):
            n_corner = notes_field(r["notes"], "corner")
            if n_corner not in DEV_DUAL_CORNERS:
                continue
            if notes_field(r["notes"], "ports") != "2":
                continue
            if notes_field(r["notes"], "err") not in (None, "", "0"):
                continue
            ws = int(r["working_set_bytes"] or 0)
            if ws < DEV_MIN_WS:
                continue
            d = fnum(notes_field(r["notes"], "duty"))
            if d is None or d < DEV_MIN_DUTY:
                continue
            mo, gi = fnum(r["complete_mops"]), fnum(r["equiv_gibs"])
            if mo is None or gi is None:
                continue
            path_label, hint = DEV_DUAL_CORNERS[n_corner]
            a = acc.setdefault((path_label, hint),
                               {"mops": [], "gibs": [], "wit": [],
                                "corners": set()})
            a["mops"].append(mo)
            a["gibs"].append(gi)
            a["corners"].add(n_corner)
            # No iMC witness on an HDM row, and this is a property of the
            # platform rather than of the run: HDM media sits behind the
            # DEVICE, so the host memory controllers cannot see it at all.
            if path_label != "HDM":
                c = fnum(notes_field(r["notes"], "imc_cas_rd_per_op"))
                if c is not None:
                    a["wit"].append(c)

    out = []
    for topos, hint, path_label, hint_label, _witness_kind in DEV_ARMS:
        a = acc.get((path_label, hint))
        if not a or not a["mops"]:
            print("[warn] no dual-port cells for %s %s" % (path_label, hint))
            continue
        rec = {
            "path": path_label,
            "hint": hint,
            "hint_label": hint_label,
            "ports": 2,
            "cells": len(a["mops"]),
            "source_rows": "|".join(sorted(a["corners"])),
            "mops_median": round(statistics.median(a["mops"]), 3),
            "mops_min": round(min(a["mops"]), 3),
            "mops_max": round(max(a["mops"]), 3),
            "gibs_median": round(statistics.median(a["gibs"]), 4),
            "gibs_min": round(min(a["gibs"]), 4),
            "gibs_max": round(max(a["gibs"]), 4),
        }
        note = ("dual-port rerun 2026-08-13 (log/dualport_rerun/, "
                "bin/bw_run --ports 2, uncore pinned MSR 0x620=0x1717, "
                "bitstream 0x2026_0813_0359)")
        if a["wit"]:
            rec["witness"] = "imc_cas_rd_per_op"
            rec["witness_min"] = round(min(a["wit"]), 4)
            rec["witness_max"] = round(max(a["wit"]), 4)
            rec["witness_note"] = note
        else:
            rec["witness"] = "none"
            rec["witness_min"] = ""
            rec["witness_max"] = ""
            rec["witness_note"] = (note + "; HDM media is behind the DEVICE, "
                                   "so the host iMC cannot witness it")
        out.append(rec)
    return out


def build_device_ceiling_run(root: str):
    """The host-DRAM levels at two ports from log/device_bw_ceiling (2026-09-01).

    Unpaced cells only (rung_mops == 0): the unpaced cell IS the ceiling
    measurement, and it is the one whose port stall fractions describe the
    path (the pacer dilutes them).  The witness column carries the host
    CXL-port flit utilisation in the H2D direction, TxC_FLITS.VALID over the
    68 B-flit rate of a x16 32 GT/s link: 0.99 says the link is full.
    """
    path = os.path.join(root, DEV_CEIL_RUN, "result.csv")
    if not os.path.exists(path):
        print("[warn] %s missing -- keeping the 2026-08-13 dual-port rows" % path)
        return []
    acc: dict[tuple, dict] = {}
    for r in load_rows(path):
        if r["row"] not in DEV_CEIL_ROWS or r["op"] not in DEV_CEIL_OPS:
            continue
        if fnum(r["rung_mops"]) != 0.0 or (r.get("gate") or "").strip():
            continue
        if r.get("ports") not in (None, "", "2"):
            continue
        key = (DEV_CEIL_ROWS[r["row"]], DEV_CEIL_OPS[r["op"]])
        a = acc.setdefault(key, {"mops": [], "util": [], "src": set()})
        a["mops"].append(fnum(r["achieved_mops"]))
        a["util"].append(fnum(r["link_util_tx"]))
        a["src"].add("%s.%s.unpaced" % (r["row"], r["op"]))
    out = []
    for _topos, hint, path_label, hint_label, _w in DEV_ARMS:
        a = acc.get((path_label, hint))
        if not a:
            continue
        gibs = [m * 64e6 / float(1 << 30) for m in a["mops"]]
        out.append({
            "path": path_label, "hint": hint, "hint_label": hint_label,
            "ports": 2, "cells": len(a["mops"]),
            "source_rows": "|".join(sorted(a["src"])),
            "mops_median": round(statistics.median(a["mops"]), 3),
            "mops_min": round(min(a["mops"]), 3),
            "mops_max": round(max(a["mops"]), 3),
            "gibs_median": round(statistics.median(gibs), 4),
            "gibs_min": round(min(gibs), 4),
            "gibs_max": round(max(gibs), 4),
            "witness": "link_util_tx",
            "witness_min": round(min(a["util"]), 4),
            "witness_max": round(max(a["util"]), 4),
            "witness_note": ("device_bw_ceiling %s (bin/bw_run --ports 2, 1 GiB "
                             "window, unpaced, 3 reps; witness = host uncore_cxlcm "
                             "TxC_FLITS.VALID / (hw_s x 926.7e6 flit/s); "
                             "doc/opened_issues/device_bw_ceiling/README.md)"
                             % os.path.basename(DEV_CEIL_RUN)),
        })
        print("device_bw_ceiling %-8s %-6s %7.1f Mops/s  link_util_tx %.3f"
              % (path_label, hint, out[-1]["mops_median"], min(a["util"])))
    return out


def write_csv(path, rows):
    if not rows:
        return
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)
    print("wrote %s (%d rows)" % (path, len(rows)))


def main() -> int:
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo-root", default=os.path.abspath(os.path.join(
                        here, "..", "..", "..", "..", "..")))
    ap.add_argument("--out-dir", default=os.path.join(here, "data"))
    a = ap.parse_args()

    os.makedirs(a.out_dir, exist_ok=True)
    host = build_host(a.repo_root)
    dev = build_device(a.repo_root)
    # The 2026-09-01 device_bw_ceiling rows replace their 2026-08-13 dual-port
    # twins (same path, same hint, ports=2); single-port rows and the HDM rows
    # are untouched.
    ceil_by_key = {(r["path"], r["hint"]): r
                   for r in build_device_ceiling_run(a.repo_root)}
    dev = [ceil_by_key.pop((r["path"], r["hint"]), r)
           if int(r.get("ports") or 1) == 2 else r for r in dev]
    dev.extend(ceil_by_key.values())
    write_csv(os.path.join(a.out_dir, "host_saturation.csv"), host)
    write_csv(os.path.join(a.out_dir, "device_ceiling.csv"), dev)

    prov = {
        "git_sha": git_sha(a.repo_root),
        "generated_by": os.path.relpath(os.path.abspath(__file__), a.repo_root),
        "arm_a_host": {
            "source_csv": HOST_CSV,
            "instrument": "bw_run --cold-pass (flush window, barrier, walk it exactly once; time the walk only)",
            "working_set_bytes": 512 * MiB,
            "direction": HOST_DIR,
            "threads_plotted": HOST_THREADS_KEEP,
            "threads_excluded": HOST_THREADS_EXCLUDED,
            "reduction": "median of 3 reps, min/max kept as the envelope",
        },
        "arm_b_device": {
            "source_csv": DEV_CSV,
            "instrument": "bw_run open loop, device actor, TGEN self-timed on the 400 MHz PLD clock",
            "min_working_set_bytes": DEV_MIN_WS,
            "min_duty": DEV_MIN_DUTY,
            "reduction": "median over every qualifying cell (rate is source-invariant)",
            "witness_rows": sorted(DEV_WITNESS_ROWS),
            "no_offered_load_knob": ("TGEN_MODE_REG carries only SERIALIZE/FENCE_WR/DUAL_PORT; "
                                     "TGEN_GAP does not exist on main and the branch version arms "
                                     "on completion, so it throttles concurrency, not offered rate"),
        },
    }
    with open(os.path.join(a.out_dir, "provenance.json"), "w") as fh:
        json.dump(prov, fh, indent=2)
        fh.write("\n")
    print("wrote %s" % os.path.join(a.out_dir, "provenance.json"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
