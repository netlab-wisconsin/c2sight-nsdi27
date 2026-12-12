#!/usr/bin/env python3
"""
File: python/experiments/dualport_rerun/dualport_sweep.py
Author: Peichen Guo (pguo36@wisc.edu)

The 800 Mops/s rerun sweeper — E0..E7 of
doc/opened_issues/bandwidth/dualport_800mops_rerun_plan.md.

WHAT THIS EXISTS TO MEASURE, and why it is not a `bw_sweep.py --ports` axis.

One TGEN port saturates a one-request-per-PLD-cycle AXI interface at ~398
Mops/s.  So every device bandwidth plateau this project has ever published is a
GENERATOR ceiling, and no single-port measurement could see past it.  The second
port doubles that ceiling to ~800 Mops/s (dualport_issue_rate.md), which makes
one question live again on every corner the project already measured: was that
number the device, or was it the generator?

The unit of this sweep is therefore a PAIR — the same corner at --ports 1 and at
--ports 2, differing in nothing else.  bw_sweep.py is organised around single
cells and its seven offline selftests count them arithmetically, so a ports axis
there would double every count and edit five formulas for no gain: the pairing,
the interleaving and the pair-level verdict all live here instead.  bw_sweep.py
keeps owning the single-port families; this file owns the pairs.

THREE THINGS THIS FILE DOES THAT THE CALLER USED TO HAVE TO REMEMBER

1. PINS THE UNCORE (MSR 0x620 = 0x1717), and restores 0x817.  This is not
   hygiene, it INVERTS THE RESULT.  On an idle package the same binary returns
   317.7 single / 317.8 dual (x1.00) with 56 % ar_stall on both ports — stable
   to 0.2 %, and a textbook shared-issue-slot fingerprint.  It is entirely the
   host uncore backpressuring the CXL IP's AR channel.  Pinned, the same arms
   read 397.9 / 789.5 (x1.98) with ar_stall = 0.  dualport_issue_rate.md §4.

2. INTERLEAVES THE ARMS.  Within a repeat, the two port counts of a pair run
   back to back, and the ORDER ALTERNATES between repeats.  A blocked A-then-B
   order lets slow drift — core frequency, ambient uncore traffic, LLC occupancy
   — land entirely on one arm, and that is enough to flip a x1.0 into a x1.2.

3. REFUSES TO RUN BESIDE ANOTHER DEVICE USER.  There is one TGEN task FSM.  Two
   drivers interleaving register writes wedged this device past every software
   recovery on 2026-08-08 and cost a power cycle.  Shared with bw_sweep.py's
   preflight_exclusive(), by import, so the binary list has one home.

READING A ROW.  Two witnesses, and neither substitutes for the other:
  * imc_cas_rd_per_op  — did the traffic reach DRAM?  ~1.00 = yes, ~0.00 = the
    DCOH served it.  A bare GiB/s is under-determined without this: hit and miss
    differ by 3.1x.
  * bstat_p{0,1}_ar_stall_frac — was the GENERATOR the limiter?  On the `nc`
    ruler a healthy row is 0 by construction (RdCurr at one AR per cycle is the
    handshake maximum), so any nonzero stall there means the row is about the
    host, not about the ports.  And bstat_p0 must read `engaged` or a two-port
    row is not a two-port row.

Usage:
    sudo python3 python/experiments/dualport_rerun/dualport_sweep.py \
         --phase E1 [--reps 3] [--out-dir log/dualport_rerun/<ts>]
    sudo ... --phase E6 --allow-device-hdm        # after hdm_device_smoke.sh
    python3 ... --selftest                        # no root, no hardware
"""

import argparse
import json
import os
import subprocess
import sys
import time

_HERE = os.path.dirname(os.path.abspath(__file__))
_REPO = os.path.abspath(os.path.join(_HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(_REPO, "python", "bandwidth"))

# One home for the process guard, the hugepage reservation, the BAR arm, the
# reset ladder and the cell runner.  Re-typing any of them here is how two
# copies of the exclusivity list come to disagree.
from bw_sweep import (                                     # noqa: E402
    KiB, MiB, DEV_MAX_TIMES, MAX_LOOPS,
    preflight_exclusive, reserve_hugepages, enable_bar, reset_ladder,
    run_cell, parse_bw_csv, parse_notes, fmt_size, sanitize, utc_now_iso,
)

BIN = os.path.join(_REPO, "bin", "bw_run")
DEFAULT_BDF = "0000:bd:00.1"

# ---------------------------------------------------------------------------
# Op budgets — per hint, because the two rulers differ by 6x
# ---------------------------------------------------------------------------
# A cell's wall time is ops / rate, and the rates in play span 127 to 800
# Mops/s.  One flat op budget therefore either makes the `nc` cells pointlessly
# short or the `shared` cells six times too long.  These are chosen so every
# cell's DEVICE time is ~0.25 s at its own expected rate: long enough that the
# per-task requeue gaps and the BSTAT shutter tail are noise, short enough that
# a clean-L3 or DCOH-warm placement has not yet decayed under it.
TARGET_OPS = {
    "nc":      200_000_000,     # ~0.25 s at 800 Mops/s, ~0.50 s at 398
    "shared":   32_000_000,     # ~0.25 s at the 127 Mops/s allocation clamp
    "owned":    32_000_000,
    "nc_push":  32_000_000,
}
# Writes were never measured above the single-port ceiling at all, so their
# budget is set from the read rulers they are compared against.
TARGET_OPS_WR = {"nc": 200_000_000, "owned": 32_000_000, "nc_push": 32_000_000}

PORTS = (1, 2)


def target_ops(dirn, hint):
    table = TARGET_OPS_WR if dirn == "wr" else TARGET_OPS
    return table.get(hint, 32_000_000)


def loops_for(ws_bytes, ops):
    """Passes over the window that spend about `ops` device requests."""
    lines = max(1, ws_bytes // 64)
    return max(1, min(MAX_LOOPS, int(round(ops / float(lines)))))


# ---------------------------------------------------------------------------
# The phases
# ---------------------------------------------------------------------------
# Each phase is a list of CORNERS.  A corner is one measurement question; the
# sweep runs it at both port counts and calls that a pair.  Sizes are
# ALLOCATION sizes for the stream ladders and WINDOW sizes for E3, which is the
# distinction that a retracted capacity claim was made over: shrinking
# the allocation below 2 MiB forces 4 KiB pages, and what you then measure is
# where a PA-scattered set starts conflict-missing, not capacity.

STREAM_SIZES = [2 * MiB, 8 * MiB, 32 * MiB]

# E3's ladder brackets the 256 KiB / 4096-line DCOH host-memory cache from both
# sides, with the two off-power points that resolve the one-way-wide cliff
# (256 K -> 320 K is 1.25x, so a plain power-of-two ladder steps straight over
# the transition).
HIT_WINDOWS = [4 * KiB, 16 * KiB, 64 * KiB, 128 * KiB, 192 * KiB,
               256 * KiB, 384 * KiB, 512 * KiB, 1 * MiB]
HIT_ALLOC = 2 * MiB          # pinned >= 2 MiB so the buffer stays hugetlb

SRC_CPUS_S1 = [36, 37, 38, 39, 40, 41, 42, 43]
SRC_CPUS_S0 = [4, 5, 6, 7, 8, 9, 10, 11]


def _split(cpus, k=8, mode="dirty"):
    return "host_%s_split:%d:%s" % (mode, k, ",".join(str(c) for c in cpus[:k]))


def corner(cid, dirn, hint, target, setup="cold", sizes=None, window=None,
           alloc=None, extra=None, hdm=False, desc=""):
    return {
        "id": cid, "dir": dirn, "hint": hint, "target": target, "setup": setup,
        "sizes": list(sizes) if sizes else list(STREAM_SIZES),
        "window": window, "alloc": alloc, "extra": list(extra or []),
        "hdm": hdm, "desc": desc,
    }


def phase_E1():
    """Non-allocating read of host DRAM — THE ruler.

    `nc` / RdCurr never allocates in the DCOH, so there is no hit regime to
    leave and the single-vs-dual RATIO is safe from cache artifacts whatever
    the working set does.  It is also the only hint whose healthy ar_stall is
    zero by construction, which is what makes it the diagnostic for the
    idle-uncore trap.  Local and remote home, because the whole
    source-invariance claim was measured under the 400 Mops/s ceiling.
    """
    return [corner("E1.nc.dram_s1", "rd", "nc", "dram:1",
                   desc="LS host DRAM, RdCurr"),
            corner("E1.nc.dram_s0", "rd", "nc", "dram:0",
                   desc="RS host DRAM, RdCurr (crosses UPI)")]


def phase_E2():
    """Allocating reads — does the ~127 Mops/s DCOH clamp move with a second port?

    The one-port measurement already says no (x0.95 with 82 % stall on both
    ports).  It is repeated here across homes and sizes because a clamp that is
    a SHARED DCOH resource and a clamp that is a per-port issue limit make the
    same single-size number, and only the port-count pair separates them.
    """
    return [corner("E2.%s.%s" % (h, t.replace(":", "_")), "rd", h, t,
                   desc="%s host DRAM, %s (allocating)" %
                        ("LS" if t.endswith("1") else "RS", h))
            for h in ("shared", "owned")
            for t in ("dram:1", "dram:0")]


def phase_E3():
    """The DCOH/HMC hit ladder — can a device-cache hit serve two per cycle?

    A hit is served at one op per PLD cycle on one port (2.5 ns, 400 Mops/s).
    Whether that is a per-port pipeline or one shared lookup port is exactly
    what a second port asks, and it has never been asked.  The ALLOCATION is
    pinned at 2 MiB and only --window-bytes varies, so every point is the same
    hugetlb buffer and the ladder is a working-set axis rather than a page-size
    axis.  `nc` is included even though RdCurr allocates nothing, because it
    DOES hit a warm host-memory cache and is the control that
    says whether any change is about hits or about allocation.
    """
    out = []
    for h in ("shared", "owned"):
        out.append(corner("E3.hit.%s" % h, "rd", h, "dram:1",
                          setup="cold", sizes=HIT_WINDOWS,
                          window=True, alloc=HIT_ALLOC,
                          desc="DCOH host-memory cache hit ladder, %s" % h))
    # The `nc` control must be WARMED WITH AN ALLOCATING HINT or it is not a
    # control at all: RdCurr allocates nothing, so under `cold` there would be
    # nothing in the device cache for any pass to hit and the row would silently
    # become the cold-DRAM row wearing an HMC name.  Warming with `shared` and
    # measuring with `nc` is the decoupling dcoh_warm's hint suffix exists for.
    out.append(corner("E3.hit.nc", "rd", "nc", "dram:1",
                      setup="dcoh_warm:shared", sizes=HIT_WINDOWS,
                      window=True, alloc=HIT_ALLOC,
                      desc="DCOH hit ladder, nc (warmed with shared)"))
    return out


def phase_E4():
    """Non-allocating write — did the old read/write parity survive?

    Parity was established with both sides pinned at the same single-port
    ceiling, which is precisely the condition under which two different limits
    are indistinguishable.
    """
    return [corner("E4.wr_nc.%s" % t.replace(":", "_"), "wr", "nc", t,
                   desc="%s host DRAM, WOWrInvF" %
                        ("LS" if t.endswith("1") else "RS"))
            for t in ("dram:1", "dram:0")]


def phase_E5():
    """Ownership write — the allocating write, against E2's allocating read."""
    return [corner("E5.wr_owned.%s" % t.replace(":", "_"), "wr", "owned", t,
                   desc="%s host DRAM, ItoMWr/RdOwnNoData" %
                        ("LS" if t.endswith("1") else "RS"))
            for t in ("dram:1", "dram:0")]


def phase_E6():
    """Device -> HDM, Host Bias.

    The open question this decides: allocating reads of HDM run at 265 Mops/s,
    2.08x the host-path clamp.  If HDM DOES scale across two ports, the shared
    resource behind the clamp is specific to the host-memory cache; if it does
    not, it is the allocator itself.  Host-DRAM controls run in the same window
    so the comparison does not cross sessions.

    GATED, and deliberately awkward to reach: an HDM PA driven with
    target_hdm=0 wedges the DCOH MSHR and only a power cycle recovers it.
    Run scripts/hdm_device_smoke.sh first — bw_run re-proves the PA range
    itself, but the smoke ladder is what proves the HINT path per hint.
    """
    out = []
    for h in ("nc", "shared", "owned"):
        out.append(corner("E6.hdm.%s" % h, "rd", h, "hdm", setup="cold_hdm",
                          sizes=[2 * MiB, 8 * MiB, 32 * MiB],
                          extra=["--allow-device-hdm"], hdm=True,
                          desc="device-attached HDM, %s, Host Bias" % h))
        out.append(corner("E6.ctl_dram.%s" % h, "rd", h, "dram:1",
                          sizes=[2 * MiB, 8 * MiB, 32 * MiB],
                          desc="host-DRAM control for the HDM row, %s" % h))
    return out


def phase_E7():
    """Source-located spot rerun — is source invariance a fact or a ceiling?

    The published claim is that no host source path is slower than the device's
    own request engine: 21 curves, all `nc` points within 386-399 Mops/s.  Every
    one of those points sat on the single-port ceiling, so the claim is only
    ever "no source is slower than 398".  At 800 the same sources are asked
    again.  One window (1 MiB, above the DCOH capacity so the DCOH is not the
    source) per row, both port counts.
    """
    rows = [
        ("s1_l2",   "dram:1", _split(SRC_CPUS_S1),             "LS core L2, M"),
        ("s1_llc",  "dram:1", _split(SRC_CPUS_S1, mode="llc"), "LS LLC, clean"),
        ("s1_dram", "dram:1", "cold",                          "LS DRAM, cold"),
        ("s0_l2",   "dram:0", _split(SRC_CPUS_S0),             "RS core L2, M"),
        ("s0_llc",  "dram:0", _split(SRC_CPUS_S0, mode="llc"), "RS LLC, clean"),
        ("s0_dram", "dram:0", "cold",                          "RS DRAM, cold"),
        ("hmc",     "dram:1", "dcoh_warm:shared",              "DCOH host cache"),
    ]
    out = []
    for rid, tgt, setup, desc in rows:
        # nc on every row; the allocating rulers only on the two DRAM anchors,
        # because above the clamp every row reads the clamp and the extra cells
        # buy nothing.
        hints = ("nc",) if not rid.endswith("dram") else ("nc", "shared", "owned")
        for h in hints:
            out.append(corner("E7.%s.%s" % (rid, h), "rd", h, tgt, setup=setup,
                              sizes=[1 * MiB], desc="%s, %s" % (desc, h)))
    return out


# fig3's device arm, verbatim.  These are the ws_bytes already frozen in
# doc/writing/plots/_archive/ws_residency/data/device_ws_ladder.csv, so the rerun
# produces rows that key 1:1 against the existing single-port ones instead of
# landing between them.  The two targets differ by two points (48 KiB and
# 96 KiB exist only on dram_s1) and that asymmetry is PRESERVED rather than
# tidied: a size present on one arm and absent on the other is what the frozen
# data says, and inventing the missing points would put cells into a published
# figure that were never measured on the original.
F3_SIZES_S1 = [4 * KiB, 8 * KiB, 16 * KiB, 32 * KiB, 48 * KiB, 64 * KiB,
               96 * KiB, 128 * KiB, 192 * KiB, 256 * KiB, 384 * KiB, 512 * KiB,
               1 * MiB, 2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB, 32 * MiB,
               64 * MiB, 96 * MiB, 128 * MiB, 192 * MiB, 256 * MiB,
               384 * MiB, 512 * MiB]
F3_SIZES_S0 = [w for w in F3_SIZES_S1 if w not in (48 * KiB, 96 * KiB)]


def f3_alloc(ws):
    """fig3 / bw_sweep's window-form allocation rule: max(2 MiB, ws)."""
    return max(2 * MiB, ws)


def phase_F3():
    """Paper Figure 3's device arm, at both port counts.

    Figure 3 is the working-set RESIDENCY view: the device streams one window
    repeatedly, so below the 256 KiB DCOH capacity the ops hit the device
    cache and above it every op goes back out on the link.  Both of its device
    curves were measured on ONE request port, which makes the hit half of each
    curve the generator's ceiling rather than the DCOH's — exactly the confound
    this rerun exists to remove, in one of the two figures the paper leans on.

    E3 already asked this question, but over 4 KiB-1 MiB on one target: the hit
    region plus one step.  Figure 3 needs 4 KiB-512 MiB on both targets,
    because the right half of the curve is what shows the clamp holding flat
    past the host LLC and past the point where the working set stops being
    resident anywhere.  Splicing one curve out of two runs of different extent
    would produce a figure whose halves mean different things, so the whole
    ladder is re-run rather than patched.

    `setup=cold` and the steady (non-repeat) stream are Figure 3's own
    contract rather than a choice made here: the steady stream IS the warmed
    re-read the residency view is about.
    """
    return [corner("F3.ws.dram_s1", "rd", "shared", "dram:1", setup="cold",
                   sizes=F3_SIZES_S1, window=True, alloc=f3_alloc,
                   desc="device -> LS DRAM, RdShared, residency ladder"),
            corner("F3.ws.dram_s0", "rd", "shared", "dram:0", setup="cold",
                   sizes=F3_SIZES_S0, window=True, alloc=f3_alloc,
                   desc="device -> RS DRAM, RdShared, residency ladder")]


PHASES = {
    "E1": ("non-allocating read, host DRAM", phase_E1),
    "E2": ("allocating read clamp", phase_E2),
    "E3": ("DCOH/HMC hit ladder", phase_E3),
    "E4": ("non-allocating write", phase_E4),
    "E5": ("ownership write", phase_E5),
    "E6": ("device -> HDM (gated)", phase_E6),
    "E7": ("source-located spot rerun", phase_E7),
    "F3": ("paper Figure 3's device arm, both port counts", phase_F3),
}
PHASE_ORDER = ["E1", "E2", "E3", "E4", "E5", "E6", "E7", "F3"]


# ---------------------------------------------------------------------------
# Cell planning
# ---------------------------------------------------------------------------

def plan(phases, reps, allow_hdm):
    """Expand corners into ordered cells.

    ORDER IS THE MEASUREMENT DESIGN, not a loop nesting detail.  The two port
    counts of one (corner, size) run adjacent so they share their ambient
    conditions, and the order within the pair flips every repeat so a monotone
    drift cancels across repeats instead of accumulating on whichever arm went
    first.
    """
    cells = []
    for pid in phases:
        for c in PHASES[pid][1]():
            if c["hdm"] and not allow_hdm:
                continue
            for rep in range(reps):
                for size in c["sizes"]:
                    order = PORTS if rep % 2 == 0 else tuple(reversed(PORTS))
                    for p in order:
                        cells.append(make_cell(pid, c, size, p, rep))
    return cells


def make_cell(pid, c, size, ports, rep):
    if c["window"]:
        # The ALLOCATION may depend on the window: fig3's ladder walks up to
        # 512 MiB, so a fixed 2 MiB allocation cannot hold it.  max(2 MiB, ws)
        # is bw_sweep.py's own window-form rule, reproduced here so the two
        # sweepers cannot drift — and 2 MiB is the floor because below it
        # plat_mem falls back to 4 KiB pages and the walk stops being
        # PA-contiguous (a retracted capacity claim was
        # caused by exactly that).
        alloc = c["alloc"](size) if callable(c["alloc"]) else c["alloc"]
        window = size
    else:
        alloc, window = size, 0
    ops = target_ops(c["dir"], c["hint"])
    name = "%s.p%d@%s" % (c["id"], ports, fmt_size(size))
    return {
        "phase": pid, "corner": c["id"], "name": name,
        "ws": alloc, "window": window, "ports": ports, "rep": rep,
        "loops": loops_for(window or alloc, ops),
        "dir": c["dir"], "hint": c["hint"], "target": c["target"],
        "setup": c["setup"], "extra": c["extra"], "desc": c["desc"],
    }


def build_argv(cell, bdf, csv_path):
    a = ["sudo", BIN, "--bdf", bdf,
         "--actor", "device", "--dir", cell["dir"], "--hint", cell["hint"],
         "--target", cell["target"], "--setup", cell["setup"],
         "--ws-bytes", str(cell["ws"])]
    if cell["window"]:
        a += ["--window-bytes", str(cell["window"])]
    a += ["--hp", "2M",
          "--loops", str(cell["loops"]),
          "--max-times", str(DEV_MAX_TIMES),
          "--ports", str(cell["ports"]),
          "--chain", "queued",
          # THE MISS WITNESS, on every row without exception.  Hit and miss
          # differ by 3.1x and the boundary is a cliff, so a bare Mops/s is
          # under-determined — it could be the CXL link or a 256 KiB on-chip
          # SRAM the link never sees.
          "--imc"]
    a += cell["extra"]
    a += ["--case", cell["name"],
          "--tag", "%s;rep=%d" % (cell["phase"], cell["rep"]),
          "--notes", "dp;phase=%s;corner=%s;ports=%d;rep=%d"
                     % (cell["phase"], cell["corner"], cell["ports"],
                        cell["rep"]),
          "--csv", csv_path]
    return a


# ---------------------------------------------------------------------------
# The uncore pin — the one host knob that inverts this measurement
# ---------------------------------------------------------------------------
# MSR 0x620 is UNCORE_RATIO_LIMIT: [6:0] max ratio, [14:8] min ratio.  0x1717
# pins both to 23 => 2.3 GHz; 0x817 is the stock (min 8, max 23) that lets the
# PCU drop the uncore when the package looks idle.  A device stream keeps the
# CORES idle by construction — that is the whole point of it — so the PCU sees
# an idle package and drops the uncore underneath a running measurement.

UNCORE_MSR = 0x620
UNCORE_PIN = 0x1717
UNCORE_RESTORE = 0x817
PIN_CPUS = (0, 32)          # one core per package


def wrmsr(cpu, reg, val):
    try:
        subprocess.run(["wrmsr", "-p", str(cpu), hex(reg), hex(val)],
                       check=True, capture_output=True)
        return True
    except (OSError, subprocess.CalledProcessError) as exc:
        print("[dp] WARNING: wrmsr -p %d %#x %#x failed (%s)" %
              (cpu, reg, val, exc))
        return False


def rdmsr(cpu, reg):
    try:
        out = subprocess.run(["rdmsr", "-p", str(cpu), hex(reg)],
                             check=True, capture_output=True, text=True)
        return int(out.stdout.strip(), 16)
    except (OSError, subprocess.CalledProcessError, ValueError):
        return None


def pin_uncore():
    before = {c: rdmsr(c, UNCORE_MSR) for c in PIN_CPUS}
    ok = all(wrmsr(c, UNCORE_MSR, UNCORE_PIN) for c in PIN_CPUS)
    after = {c: rdmsr(c, UNCORE_MSR) for c in PIN_CPUS}
    print("[dp] uncore 0x620: %s -> %s (%s)" %
          (before, after, "pinned 2.3 GHz" if ok else "PIN FAILED"))
    return {"before": before, "after": after, "ok": ok}


def restore_uncore():
    for c in PIN_CPUS:
        wrmsr(c, UNCORE_MSR, UNCORE_RESTORE)
    print("[dp] uncore 0x620 restored to %#x" % UNCORE_RESTORE)


def unfreeze_pmon():
    """Clear the uncore PMON global freeze on both packages.

    Our own tools set MSR 0x2ff0 bit 0 and never clear it, so every programmable
    uncore counter — including the iMC witness this sweep relies on — silently
    reads 0 until somebody writes it back.  The
    bit can READ zero while the counters are still dead, so this is issued
    unconditionally rather than checked first.
    """
    for c in PIN_CPUS:
        wrmsr(c, 0x2FF0, 0)


# ---------------------------------------------------------------------------
# Verdicts
# ---------------------------------------------------------------------------
# The gates a row must pass before its rate means anything.  They are applied
# after the run, printed in the report, and carried in the summary JSON — a row
# that fails one is not a slow row, it is not a measurement.

DUTY_MIN = 0.90             # engine busy / wall; below this the requeue gap is
                            # the measurement
NC_STALL_MAX = 0.02         # ar_stall on the nc ruler: 0 by construction, so
                            # anything real here is the host uncore

# E3 IS EXEMPT FROM THE DUTY GATE, and that is a property of the ladder rather
# than a concession.  A window ladder walks a few KiB per pass, so one pass is
# one short TGEN task and the host requeue gap between tasks dwarfs the device
# time: duty falls to ~0.05 at the small end BY CONSTRUCTION.  The number that
# survives is complete_mops, which is the HARDWARE frame (completed ops over
# the engine's own busy cycles) and excludes the gap entirely.  This is the
# same reason plot_bw.py draws the window-bend family hardware-frame only.
# What must NOT be exempted is the equiv_gibs/wall column on those rows — it is
# a wall-frame number and on a window cell it means nothing.
LOW_DUTY_PHASES = {"E3", "F3"}


def summarize(csv_path):
    try:
        rows = parse_bw_csv(csv_path)
    except OSError:
        return []
    out = []
    for r in rows:
        n = parse_notes(r.get("notes") or "")
        if n.get("corner") is None:
            continue                       # not one of ours
        out.append({
            "corner": n.get("corner"), "phase": n.get("phase"),
            # `dir` is not a bw_run CSV column, so it is recovered from the
            # case name this sweep controls.  Several gates below are
            # read-only and would misfire on a write row without it.
            "dir": "wr" if ".wr_" in (r.get("case") or "") else "rd",
            "ports": int(n.get("ports") or 0), "rep": int(n.get("rep") or 0),
            "ws": r.get("working_set_bytes"),
            "window": _f(n.get("window_bytes")),
            "hint": r.get("hint"), "case": r.get("case"),
            "mops": r.get("complete_mops"), "gibs": r.get("equiv_gibs"),
            "duty": _f(n.get("duty")), "err": n.get("err"),
            "cas_rd_per_op": _f(n.get("imc_cas_rd_per_op")),
            "cas_wr": _f(n.get("imc_cas_wr")),
            "bstat_ok": n.get("bstat_ok"),
            "bstat_identities": n.get("bstat_identities"),
            "p0": n.get("bstat_p0"),
            "p1_stall": _f(n.get("bstat_p1_ar_stall_frac")),
            "p0_stall": _f(n.get("bstat_p0_ar_stall_frac")),
            "p1_aw_stall": _f(n.get("bstat_p1_aw_stall_frac")),
            "p0_aw_stall": _f(n.get("bstat_p0_aw_stall_frac")),
            "inflight_max": _f(n.get("bstat_rd_inflight_max")),
            "bstat_mops": _f(n.get("bstat_mops")),
        })
    return out


def _f(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def row_flags(row):
    """Every reason this row is not publishable, as a list of short strings."""
    bad = []
    if row["err"] not in (None, "0"):
        bad.append("err=%s" % row["err"])
    if row["mops"] in (None, 0):
        bad.append("no-rate")
    if (row["duty"] is not None and row["duty"] < DUTY_MIN
            and row.get("phase") not in LOW_DUTY_PHASES):
        bad.append("duty=%.2f" % row["duty"])
    if row["bstat_ok"] == "0":
        bad.append("no-bstat")
    if row["bstat_identities"]:
        bad.append("bstat-identity-FAIL")
    if row["ports"] == 2 and row["p0"] and row["p0"] != "engaged":
        bad.append("p0=%s" % row["p0"])
    # NONZERO ar_stall ON THE nc RULER MEANS "THE GENERATOR WAS NOT THE
    # LIMITER" — it does NOT by itself name what was.  RdCurr at one AR per
    # cycle is the AXI handshake maximum, so a generator-limited row stalls 0 by
    # construction.  On HOST-attached memory the usual cause is an unpinned host
    # uncore backpressuring the CXL IP (dualport_issue_rate.md §4).  On an HDM
    # target it is the device's own media path: the E6 rows stall 0.17 at ONE
    # port with the uncore pinned and their host-DRAM control stalling 0.0000 in
    # the same run window.  Same flag, opposite subject — read the target before
    # concluding anything from it.
    # RdCurr at one AR per cycle is the AXI handshake maximum, so a healthy row
    # stalls 0 by construction.  An allocating hint stalls ~82 % on a perfectly
    # healthy row (the DCOH allocator is SUPPOSED to be the limiter there), and
    # a WRITE row stalls ~46 % on both ports with the two ports summing to
    # 1.0 AW/cycle — which is a finding about the write path, not a fault.
    if row["hint"] == "nc" and row.get("dir", "rd") == "rd":
        for k in ("p1_stall", "p0_stall"):
            v = row[k]
            if v is not None and v > NC_STALL_MAX:
                bad.append("%s=%.2f(not-gen-limited)" % (k, v))
    # RD_INFLIGHT_MAX counts READ occupancy.  It is 0 on every write row by
    # construction, so gating on it there would flag every write cell as
    # serialized.  On a read row it is the only tell for a leaked
    # TGEN_MODE[0]: SERIALIZE pins each port to one outstanding request and
    # collapses the rate while the batch still reports SUCCESS and every
    # identity still holds.
    if (row.get("dir", "rd") == "rd" and row["inflight_max"] is not None
            and row["inflight_max"] <= 8):
        bad.append("inflight<=8(serialized?)")
    return bad


def pair_report(rows, stream=sys.stdout):
    """One line per (corner, size): single, dual, ratio, and the gates."""
    key = {}
    for r in rows:
        k = (r["corner"], r["window"] or r["ws"])
        key.setdefault(k, {}).setdefault(r["ports"], []).append(r)

    w = stream.write
    w("\n%-26s %10s %9s %9s %6s  %-18s %s\n" %
      ("corner", "size", "p1 Mops", "p2 Mops", "x", "cas/op p1,p2", "flags"))
    w("-" * 118 + "\n")
    pairs = []
    for (corner_id, size), byport in sorted(key.items(),
                                            key=lambda kv: (kv[0][0], kv[0][1])):
        best = {}
        flags = []
        for p in PORTS:
            rs = byport.get(p) or []
            clean = [r for r in rs if not row_flags(r)]
            # The MAX over repeats, and this is a design choice with a reason:
            # interference on this rig is one-sided.  Ambient traffic, an
            # un-ramped core and a cold uncore can only slow a run down; nothing
            # makes it faster than the hardware allows.  So the max is the
            # least-contaminated observation, not the luckiest one — and every
            # repeat is in the CSV, so the spread stays auditable.
            pool = clean or rs
            best[p] = max((r["mops"] or 0) for r in pool) if pool else None
            for r in rs:
                flags += ["p%d:%s" % (p, f) for f in row_flags(r)]
            if rs and not clean:
                flags.append("p%d:ALL-REPS-FLAGGED" % p)
        cas = []
        for p in PORTS:
            rs = [r for r in (byport.get(p) or [])
                  if r["cas_rd_per_op"] is not None]
            cas.append("%.2f" % max(r["cas_rd_per_op"] for r in rs) if rs
                       else "-")
        ratio = (best[2] / best[1]) if (best.get(1) and best.get(2)) else None
        w("%-26s %10s %9s %9s %6s  %-18s %s\n" %
          (corner_id, fmt_size(int(size or 0)),
           "%.1f" % best[1] if best.get(1) else "-",
           "%.1f" % best[2] if best.get(2) else "-",
           "%.2f" % ratio if ratio else "-",
           ",".join(cas),
           " ".join(sorted(set(flags)))[:44]))
        pairs.append({"corner": corner_id, "size": size,
                      "p1_mops": best.get(1), "p2_mops": best.get(2),
                      "ratio": ratio, "flags": sorted(set(flags))})
    return pairs


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def parse_args(argv=None):
    ap = argparse.ArgumentParser(
        description="Dual-port (800 Mops/s) rerun sweep, E0..E7.")
    ap.add_argument("--phase", default="E1",
                    help="comma list of %s, or 'all'" % ",".join(PHASE_ORDER))
    ap.add_argument("--reps", type=int, default=3,
                    help="repeats per (corner, size, ports) (default 3)")
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--out-dir", default=None)
    ap.add_argument("--allow-device-hdm", action="store_true",
                    help="include the E6 HDM rows; run "
                         "scripts/hdm_device_smoke.sh first")
    ap.add_argument("--force-shared", action="store_true",
                    help="run even though another process holds the device "
                         "(this wedged the box once; you need a reason)")
    ap.add_argument("--no-uncore-pin", action="store_true",
                    help="skip the MSR 0x620 pin. Only for reproducing the "
                         "idle-uncore artifact on purpose.")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the plan; touch no hardware")
    ap.add_argument("--selftest", action="store_true")
    return ap.parse_args(argv)


def selected_phases(spec):
    if spec.strip().lower() == "all":
        return list(PHASE_ORDER)
    out = []
    for tok in spec.split(","):
        tok = tok.strip().upper()
        if tok not in PHASES:
            print("unknown phase %r; known: %s" % (tok, ",".join(PHASE_ORDER)))
            sys.exit(2)
        out.append(tok)
    return out


def do_selftest():
    """Offline checks that encode this sweep's measurement premises."""
    fails = []

    cells = plan(PHASE_ORDER, reps=2, allow_hdm=True)
    if not cells:
        fails.append("plan produced no cells")

    # 1. Every corner exists at BOTH port counts, at every size.  A pair with a
    #    missing arm is not a comparison, and it is the single easiest way for
    #    this sweep to silently degrade into another single-port run.
    seen = {}
    for c in cells:
        seen.setdefault((c["corner"], c["window"] or c["ws"], c["rep"]),
                        set()).add(c["ports"])
    lonely = [k for k, v in seen.items() if v != set(PORTS)]
    if lonely:
        fails.append("%d (corner,size,rep) without both ports, e.g. %s"
                     % (len(lonely), lonely[0]))

    # 2. The pair must be adjacent in run order, or the two arms do not share
    #    their ambient conditions and the interleaving buys nothing.
    for i in range(0, len(cells) - 1, 2):
        a, b = cells[i], cells[i + 1]
        if (a["corner"], a["ws"], a["window"], a["rep"]) != \
           (b["corner"], b["ws"], b["window"], b["rep"]) or \
           {a["ports"], b["ports"]} != set(PORTS):
            fails.append("cells %d/%d are not a pair: %s / %s"
                         % (i, i + 1, a["name"], b["name"]))
            break

    # 3. The order must ALTERNATE across repeats, or a monotone drift lands on
    #    one arm every time and the pair inherits it.
    firsts = {}
    for i in range(0, len(cells) - 1, 2):
        c = cells[i]
        firsts.setdefault((c["corner"], c["ws"], c["window"]), []).append(
            c["ports"])
    for k, v in firsts.items():
        if len(v) >= 2 and len(set(v)) == 1:
            fails.append("pair %s never alternates its arm order (%s)" % (k, v))
            break

    # 4. Every cell must produce a legal bw_run argv: the harness refuses
    #    ports=2 together with --trace-window / --axi-sample / --device-bias, so
    #    a phase that grew one of those would fail on hardware, not here.
    banned = {"--trace-window", "--axi-sample", "--device-bias"}
    for c in cells:
        argv = build_argv(c, DEFAULT_BDF, "/dev/null")
        if c["ports"] == 2 and banned & set(argv):
            fails.append("%s emits a flag bw_run refuses with --ports 2" %
                         c["name"])
            break
        if "--imc" not in argv:
            fails.append("%s has no miss witness (--imc)" % c["name"])
            break

    # 5. E3 must vary the WINDOW and pin the ALLOCATION >= 2 MiB.  Sizing a
    #    device working set by shrinking the allocation forces 4 KiB pages, and
    #    a retracted capacity claim was caused by exactly that.
    for c in cells:
        if c["phase"] not in ("E3", "F3"):
            continue
        if c["window"] == 0:
            fails.append("%s cell %s has no --window-bytes"
                         % (c["phase"], c["name"]))
            break
        if c["ws"] < max(2 * MiB, c["window"]):
            fails.append("%s cell %s allocates %d B, under its own "
                         "window" % (c["phase"], c["name"], c["ws"]))
            break

    # 6. Op budgets must be hint-aware, or the allocating cells run 6x long.
    if TARGET_OPS["nc"] <= TARGET_OPS["shared"]:
        fails.append("nc budget must exceed the allocating one (rates differ 6x)")

    # 7. The HDM rows must be gated, and must be the ONLY gated ones.
    ungated = [c for c in plan(PHASE_ORDER, 1, allow_hdm=False)
               if "hdm" in c["target"]]
    if ungated:
        fails.append("HDM cell %s survived without --allow-device-hdm"
                     % ungated[0]["name"])
    gated = [c for c in plan(PHASE_ORDER, 1, allow_hdm=True)
             if "hdm" in c["target"]]
    if not gated:
        fails.append("--allow-device-hdm produced no HDM cells")
    for c in gated:
        if "--allow-device-hdm" not in build_argv(c, DEFAULT_BDF, "/dev/null"):
            fails.append("HDM cell %s does not pass --allow-device-hdm through"
                         % c["name"])
            break

    # 8. row_flags must actually reject the two failure modes this sweep exists
    #    to notice, or the report is decorative.
    base = dict(err="0", mops=400.0, duty=0.99, bstat_ok="1",
                bstat_identities=None, ports=2, p0="engaged", hint="nc",
                p1_stall=0.0, p0_stall=0.0, inflight_max=400.0)
    if row_flags(dict(base)):
        fails.append("row_flags rejects a healthy row: %s"
                     % row_flags(dict(base)))
    if not row_flags(dict(base, p0="never_offered")):
        fails.append("row_flags accepts a two-port row where port 0 never fired")
    if not row_flags(dict(base, p1_stall=0.56)):
        fails.append("row_flags accepts 56 % nc ar_stall (the idle-uncore trap)")
    if not row_flags(dict(base, inflight_max=1.0)):
        fails.append("row_flags accepts a serialized row")
    if row_flags(dict(base, hint="shared", p1_stall=0.82)):
        fails.append("row_flags rejects the EXPECTED 82 % stall of an "
                     "allocating hint")
    # A write row: no AR traffic at all, so inflight_max is 0 and the AR-stall
    # ruler does not apply.  The first two-port write ever measured was
    # reported as a configuration bug by exactly these two gates.
    wr = dict(base, hint="nc", dir="wr", inflight_max=0.0, p1_stall=None,
              p0_stall=None)
    if row_flags(wr):
        fails.append("row_flags rejects a healthy WRITE row: %s" % row_flags(wr))

    for f in fails:
        print("[FAIL] %s" % f)
    if not fails:
        print("[PASS] plan: %d cells, %d pairs, all gates checked"
              % (len(cells), len(cells) // 2))
    return 1 if fails else 0


def main(argv=None):
    args = parse_args(argv)
    if args.selftest:
        return do_selftest()

    phases = selected_phases(args.phase)
    cells = plan(phases, args.reps, args.allow_device_hdm)
    if not cells:
        print("[dp] nothing to run (did you mean --allow-device-hdm?)")
        return 2

    out_dir = args.out_dir or os.path.join(
        _REPO, "log", "dualport_rerun",
        time.strftime("%Y%m%d_%H%M%S"))
    csv_path = os.path.join(out_dir, "dualport.csv")

    print("[dp] phases=%s reps=%d cells=%d (%d pairs)"
          % (",".join(phases), args.reps, len(cells), len(cells) // 2))
    print("[dp] out-dir %s" % out_dir)
    if args.dry_run:
        for c in cells:
            print("   %-34s ws=%-8s win=%-8s loops=%-6d ports=%d"
                  % (c["name"], fmt_size(c["ws"]),
                     fmt_size(c["window"]) if c["window"] else "-",
                     c["loops"], c["ports"]))
        return 0

    if not preflight_exclusive(args.force_shared):
        return 2

    os.makedirs(os.path.join(out_dir, "raw"), exist_ok=True)

    nodes = (0, 1, 2) if any("hdm" in c["target"] for c in cells) else (0, 1)
    hp = reserve_hugepages(cells, nodes=nodes)
    enable_bar(args.bdf)
    unfreeze_pmon()
    pin = None if args.no_uncore_pin else pin_uncore()

    manifest = {
        "started": utc_now_iso(), "phases": phases, "reps": args.reps,
        "bdf": args.bdf, "cells": len(cells), "hugepages": hp,
        "uncore_pin": pin, "csv": csv_path, "argv": sys.argv,
        "results": [],
    }
    t0 = time.time()
    fails = 0
    try:
        for i, c in enumerate(cells, 1):
            argvv = build_argv(c, args.bdf, csv_path)
            log = os.path.join(out_dir, "raw", "%s.log" % sanitize(c["name"]))
            print("[%3d/%d] %-34s ports=%d rep=%d"
                  % (i, len(cells), c["name"], c["ports"], c["rep"]))
            rc, secs, to = run_cell(argvv, log)
            if rc != 0:
                print("        rc=%d%s — reset ladder, one retry"
                      % (rc, " TIMEOUT" if to else ""))
                reset_ladder(args)
                rc, secs, to = run_cell(argvv, log)
                if rc != 0:
                    fails += 1
                    print("        rc=%d again; recorded and continuing" % rc)
                    reset_ladder(args)
            manifest["results"].append(
                {"name": c["name"], "ports": c["ports"], "rep": c["rep"],
                 "rc": rc, "secs": round(secs, 2), "timed_out": to,
                 "argv": argvv})
    finally:
        if pin:
            restore_uncore()
        manifest["finished"] = utc_now_iso()
        manifest["wall_s"] = round(time.time() - t0, 1)
        manifest["failed_cells"] = fails
        with open(os.path.join(out_dir, "run_manifest.json"), "w") as f:
            json.dump(manifest, f, indent=1)

    rows = summarize(csv_path)
    rep_path = os.path.join(out_dir, "report.txt")
    with open(rep_path, "w") as f:
        f.write("dualport rerun %s  phases=%s reps=%d\n"
                % (manifest["finished"], ",".join(phases), args.reps))
        pairs = pair_report(rows, f)
    pair_report(rows)
    with open(os.path.join(out_dir, "pairs.json"), "w") as f:
        json.dump(pairs, f, indent=1)

    print("\n[dp] %d cells, %d failed, %.0f s" % (len(cells), fails,
                                                  time.time() - t0))
    print("[dp] csv    %s" % csv_path)
    print("[dp] report %s" % rep_path)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
